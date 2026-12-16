/*
╔══════════════════════════════════════════════════════════════════════════════╗
║                       XMQ Message QUEUE — sample extension                   ║
╟──────────────────────────────────────────────────────────────────────────────╢
║  copyright            © 1999-2026 by Alexey Parshin                          ║
║  email                alexeyp@gmail.com                                      ║
╟──────────────────────────────────────────────────────────────────────────────╢
║  This sample is placed in the public domain, or under CC0 1.0 where that is   ║
║  not possible. Copy it into your own extension, closed or open, without       ║
║  attribution or obligation — it exists to be copied. Note that this differs   ║
║  from the broker itself, which is under the Mozilla Public License 2.0.       ║
╚══════════════════════════════════════════════════════════════════════════════╝
*/

/**
 * @file UserDatabase.cpp
 * @brief Authentication against the broker's SQL user database.
 *
 * This is the extension a standalone broker runs. It answers CONNECT from the same tables the
 * configuration interface edits - xmq_user and its groups - so an account added on the Users screen
 * can connect a second later, on any node sharing the database.
 *
 * It is also the worked example for an extension that has a store. Everything an LDAP or OIDC
 * extension has to get right is here and is the same: a connection made once and reused, a blocking
 * lookup on the broker's own thread, four answers rather than two, and an outage told apart from a
 * wrong password.
 *
 * ## The four answers
 *
 *  - ALLOW - the account exists, is enabled, and the password verifies.
 *  - DENY - the account exists and something about it says no.
 *  - SUBSYSTEM_ERROR - the database could not be reached. Not DENY, which would tell a client with
 *    perfectly good credentials that they are wrong, and not NOT_HANDLED, which would hand them to
 *    whoever is next and make an outage look like somebody else's user.
 *  - NOT_HANDLED - only for a client with no username, which is the broker's anonymous policy to
 *    decide, and for an unknown account when the configuration asks for that.
 *
 * ## Why the password check is a copy
 *
 * The verifier below reads the formats the broker can store: its own
 * `pbkdf2-sha256$iterations$salt$hash`, and the ones a Mosquitto import copies as they are -
 * `$7$` PBKDF2-SHA512, `$6$` SHA512-crypt where the platform has crypt(), and `$argon2id$` where
 * OpenSSL is 3.2 or newer. It is deliberately a second implementation: an extension includes no
 * broker header, and that boundary is worth more than the lines saved. What keeps the two honest is
 * that the tests hash with the broker's own code and verify with this one, so a change to either
 * format is a failing test rather than a broker that stops admitting anybody.
 *
 * ## What it does not do
 *
 * No groups and no permissions: authorisation is a separate capability and a later version. The
 * account's group membership is in the database and is read by the authorizer, not by this.
 */

#include <extension/XmqExtension.h>

#include <sptk5/db/AutoDatabaseConnection.h>
#include <sptk5/db/DatabaseConnectionPool.h>
#include <sptk5/db/DatabaseConnectionString.h>
#include <sptk5/db/Query.h>

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>

#include <sptk5/Base64.h>

#if defined(XMQ_HAVE_CRYPT)
#include <unistd.h>
#include <mutex>
#endif

#if OPENSSL_VERSION_NUMBER >= 0x30200000L
#include <openssl/core_names.h>
#include <openssl/kdf.h>
#include <openssl/params.h>
#endif

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <thread>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <vector>

namespace {

constexpr std::string_view algorithmName = "pbkdf2-sha256";

/// One connection per authentication thread the broker keeps, and no more: the pool is not the
/// place to discover that a database has a connection limit.
constexpr size_t connections = 4;

/// How long a borrower waits for one of them before the pool gives up and the client is refused.
/// Short, because the wait happens on the CONNECT path: a database that is not answering must cost
/// a refused connection, not a minute in which every connection is refused.
constexpr auto connectionTimeout = std::chrono::seconds(5);

/// Seconds a verified password is remembered when the settings name no expiry. An account is read
/// from the database at most once per this interval, so a burst of connections costs one read.
constexpr int passwordExpirationDefaultSeconds = 60;

/// Hex to bytes, refusing anything that is not hex rather than reading it as zero - a verifier with
/// a damaged salt must fail to verify, not verify against the wrong salt.
bool fromHex(const std::string_view text, std::vector<unsigned char>& bytes)
{
    if (text.size() % 2 != 0)
    {
        return false;
    }

    bytes.clear();
    bytes.reserve(text.size() / 2);
    for (size_t at = 0; at < text.size(); at += 2)
    {
        unsigned  value = 0;
        const auto result = std::from_chars(text.data() + at, text.data() + at + 2, value, 16);
        if (result.ec != std::errc() || result.ptr != text.data() + at + 2)
        {
            return false;
        }
        bytes.push_back(static_cast<unsigned char>(value));
    }
    return true;
}

bool decodeBase64(const std::string_view text, std::vector<unsigned char>& bytes)
{
    std::string padded(text);
    padded.append((4 - padded.size() % 4) % 4, '=');
    try
    {
        sptk::Buffer decoded;
        sptk::Base64::decode(decoded, sptk::String(padded));
        bytes.assign(reinterpret_cast<const unsigned char*>(decoded.data()),
                     reinterpret_cast<const unsigned char*>(decoded.data()) + decoded.bytes());
        return !bytes.empty();
    }
    catch (const sptk::Exception&)
    {
        return false;
    }
}

/// Mosquitto 2.0: $7$iterations$base64-salt$base64-hash, PBKDF2-HMAC-SHA512.
bool verifyMosquitto7(const std::string& password, const std::string_view stored)
{
    const auto third = stored.find('$', 3);
    const auto fourth = third == std::string_view::npos ? third : stored.find('$', third + 1);
    if (third == std::string_view::npos || fourth == std::string_view::npos)
    {
        return false;
    }

    int        iterations = 0;
    const auto iterationText = stored.substr(3, third - 3);
    if (std::from_chars(iterationText.data(), iterationText.data() + iterationText.size(), iterations).ec !=
            std::errc() ||
        iterations < 1)
    {
        return false;
    }

    std::vector<unsigned char> salt;
    std::vector<unsigned char> expected;
    if (!decodeBase64(stored.substr(third + 1, fourth - third - 1), salt) ||
        !decodeBase64(stored.substr(fourth + 1), expected) || expected.size() != 64)
    {
        return false;
    }

    std::vector<unsigned char> derived(expected.size());
    if (PKCS5_PBKDF2_HMAC(password.data(), static_cast<int>(password.size()), salt.data(),
                          static_cast<int>(salt.size()), iterations, EVP_sha512(),
                          static_cast<int>(derived.size()), derived.data()) != 1)
    {
        return false;
    }
    return CRYPTO_memcmp(derived.data(), expected.data(), derived.size()) == 0;
}

/// Mosquitto 1.6: $6$salt$hash, checked by the platform's crypt().
bool verifySha512Crypt(const std::string& password, const std::string_view stored)
{
#if defined(XMQ_HAVE_CRYPT)
    static std::mutex cryptMutex;
    const std::lock_guard lock(cryptMutex);
    const char* computed = crypt(password.c_str(), std::string(stored).c_str());
    if (computed == nullptr)
    {
        return false;
    }
    const std::string_view answer(computed);
    return answer.size() == stored.size() &&
           CRYPTO_memcmp(answer.data(), stored.data(), answer.size()) == 0;
#else
    (void)password;
    (void)stored;
    return false;
#endif
}

struct Argon2Params
{
    uint32_t                  m_memory {0};
    uint32_t                  m_iterations {0};
    uint32_t                  m_lanes {0};
    std::vector<unsigned char> m_salt;
    std::vector<unsigned char> m_hash;
};

bool parseArgon2(const std::string_view stored, Argon2Params& params)
{
    if (!stored.starts_with("$argon2id$"))
    {
        return false;
    }
    std::vector<std::string_view> parts;
    size_t start = 1;
    while (start <= stored.size())
    {
        const auto end = stored.find('$', start);
        parts.push_back(stored.substr(start, end == std::string_view::npos ? std::string_view::npos : end - start));
        if (end == std::string_view::npos)
        {
            break;
        }
        start = end + 1;
    }
    if (parts.size() != 5 || parts[1].substr(0, 2) != "v=")
    {
        return false;
    }
    const std::string version(parts[1]);
    const std::string cost(parts[2]);
    unsigned number = 0;
    unsigned memory = 0;
    unsigned iterations = 0;
    unsigned lanes = 0;
    if (sscanf(version.c_str(), "v=%u", &number) != 1 || number != 0x13 ||
        sscanf(cost.c_str(), "m=%u,t=%u,p=%u", &memory, &iterations, &lanes) != 3 ||
        memory == 0 || iterations == 0 || lanes == 0)
    {
        return false;
    }
    params.m_memory = memory;
    params.m_iterations = iterations;
    params.m_lanes = lanes;
    return decodeBase64(parts[3], params.m_salt) && decodeBase64(parts[4], params.m_hash);
}

/// Mosquitto 2.1: Argon2id, checked by OpenSSL 3.2 and newer.
bool verifyArgon2id(const std::string& password, const std::string_view stored)
{
#if OPENSSL_VERSION_NUMBER >= 0x30200000L
    Argon2Params params;
    if (!parseArgon2(stored, params))
    {
        return false;
    }
    EVP_KDF* kdf = EVP_KDF_fetch(nullptr, "ARGON2ID", nullptr);
    if (kdf == nullptr)
    {
        return false;
    }
    EVP_KDF_CTX* context = EVP_KDF_CTX_new(kdf);
    EVP_KDF_free(kdf);
    if (context == nullptr)
    {
        return false;
    }
    uint32_t version = 0x13;
    uint32_t memory = params.m_memory;
    uint32_t iterations = params.m_iterations;
    uint32_t lanes = params.m_lanes;
    uint32_t threads = params.m_lanes;
    OSSL_PARAM parameters[] = {
        OSSL_PARAM_construct_octet_string(OSSL_KDF_PARAM_PASSWORD,
                                           const_cast<char*>(password.data()), password.size()),
        OSSL_PARAM_construct_octet_string(OSSL_KDF_PARAM_SALT,
                                           params.m_salt.data(), params.m_salt.size()),
        OSSL_PARAM_construct_uint(OSSL_KDF_PARAM_ARGON2_VERSION, &version),
        OSSL_PARAM_construct_uint(OSSL_KDF_PARAM_ARGON2_MEMCOST, &memory),
        OSSL_PARAM_construct_uint(OSSL_KDF_PARAM_ITER, &iterations),
        OSSL_PARAM_construct_uint(OSSL_KDF_PARAM_ARGON2_LANES, &lanes),
        OSSL_PARAM_construct_uint(OSSL_KDF_PARAM_THREADS, &threads),
        OSSL_PARAM_END
    };
    std::vector<unsigned char> derived(params.m_hash.size());
    const int ok = EVP_KDF_derive(context, derived.data(), derived.size(), parameters);
    EVP_KDF_CTX_free(context);
    return ok == 1 && CRYPTO_memcmp(derived.data(), params.m_hash.data(), derived.size()) == 0;
#else
    (void)password;
    (void)stored;
    return false;
#endif
}

/// Does this password produce this verifier? The other half of the broker's PasswordHash::hash().
bool verify(const std::string& password, const std::string& stored)
{
    if (stored.starts_with("$7$"))
    {
        return verifyMosquitto7(password, stored);
    }
    if (stored.starts_with("$6$"))
    {
        return verifySha512Crypt(password, stored);
    }
    if (stored.starts_with("$argon2id$"))
    {
        return verifyArgon2id(password, stored);
    }

    const std::string_view view(stored);

    const auto first = view.find('$');
    const auto second = first == std::string_view::npos ? first : view.find('$', first + 1);
    const auto third = second == std::string_view::npos ? second : view.find('$', second + 1);
    if (third == std::string_view::npos)
    {
        return false;
    }

    if (view.substr(0, first) != algorithmName)
    {
        return false;
    }

    int        iterations = 0;
    const auto iterationText = view.substr(first + 1, second - first - 1);
    if (std::from_chars(iterationText.data(), iterationText.data() + iterationText.size(), iterations).ec !=
            std::errc() ||
        iterations < 1)
    {
        return false;
    }

    std::vector<unsigned char> salt;
    std::vector<unsigned char> expected;
    if (!fromHex(view.substr(second + 1, third - second - 1), salt) ||
        !fromHex(view.substr(third + 1), expected) || expected.empty())
    {
        return false;
    }

    std::vector<unsigned char> derived(expected.size());
    if (PKCS5_PBKDF2_HMAC(password.data(), static_cast<int>(password.size()), salt.data(),
                          static_cast<int>(salt.size()), iterations, EVP_sha256(),
                          static_cast<int>(derived.size()), derived.data()) != 1)
    {
        return false;
    }

    // Constant-time: the number of leading bytes that matched is not something a client should be
    // able to measure.
    return CRYPTO_memcmp(derived.data(), expected.data(), expected.size()) == 0;
}

/// How this database spells a key it assigns itself. The three the broker's own store supports are
/// the three worth knowing here; anything else is a database this extension has not been tried
/// against, and saying so beats guessing at its dialect.
std::string serialColumn(const std::string& driver, std::string& problem)
{
    if (driver.starts_with("sqlite"))
    {
        // AUTOINCREMENT rather than the bare rowid alias: SQLite otherwise hands the id of a
        // deleted row to the next insert, and an id that comes back is an id something else may
        // still be pointing at.
        return "integer primary key autoincrement";
    }
    if (driver.starts_with("postgres"))
    {
        return "serial primary key";
    }
    if (driver.starts_with("mysql") || driver.starts_with("mariadb"))
    {
        return "int auto_increment primary key";
    }

    problem = "This extension does not know how " + driver +
              " spells an auto-assigned key, so it cannot create its table there."
              "\n\nCreate xmq_user by hand, or use SQLite, PostgreSQL, MySQL or MariaDB.";
    return {};
}

std::string tableSuffix(const std::string& driver)
{
    return driver.starts_with("mysql") || driver.starts_with("mariadb") ? " ENGINE=InnoDB" : "";
}

/**
 * @brief Remembers what verifying a password answered, so the cost is paid once.
 *
 * Without this the extension cannot carry the CONNECT path at all. PBKDF2-HMAC-SHA256 at 10000
 * iterations is about 1.13 ms, and the broker hands every connection to an authenticator over a
 * pool of four threads: some 3500 connections a second, and a burst larger than the queue behind
 * them is refused outright. That is what a scenario run does in its first second.
 *
 * Refusals are kept as well as admissions. Otherwise a client sending wrong passwords costs a full
 * KDF each time, which is a way to spend the broker's cores from outside. A corrected password
 * hashes to a different entry and is verified properly, so keeping refusals delays no repair.
 *
 * Nothing here holds a password. An entry is found by a SipHash-2-4 of the credentials under a key
 * made when the process starts and never written anywhere, so a core file yields nothing replayable.
 *
 * Direct-mapped and fixed in size: a collision overwrites, and a miss is not a failure - it falls
 * through to a real verification, which is correct and merely slower.
 *
 * **An entry lives as long as the configured password expiration, a minute by default, and there
 * is nothing that can cut it short.** The broker's own cache has a lifetime of its own but also
 * forgets everything the moment an account changes; an extension is not told when the Users screen
 * edits one. So a password changed or an account disabled there keeps working here until the entry
 * expires. That is the cost of the cache, and it is why the lifetime defaults to a minute rather
 * than an hour: it is the longest an answer can be wrong.
 */
class VerificationCache
{
public:
    VerificationCache()
    {
        if (RAND_bytes(m_key.data(), static_cast<int>(m_key.size())) != 1)
        {
            // Without a key there is nothing safe to index by, so the cache stays off and every
            // verification is done properly. Slower, never wrong.
            m_usable = false;
        }
    }

    /**
     * @brief How long an entry is kept, from the password expiration setting.
     *
     * Zero turns the cache off: every authentication then reads the account, which is what an
     * operator asking for no expiration window means. Entries already stored keep the lifetime they
     * were stored with and expire on their own.
     */
    void lifetime(const std::chrono::milliseconds value)
    {
        m_lifetimeMs.store(value.count(), std::memory_order_relaxed);
    }

    enum class Answer
    {
        Unknown,
        Allowed,
        Refused
    };

    Answer look(const std::string& username, const std::string& password) const
    {
        if (!m_usable)
        {
            return Answer::Unknown;
        }

        const auto digest = tag(username, password);
        const std::shared_lock lock(m_mutex);

        const auto& slot = m_slots[index(digest)];
        if (slot.m_expiresAtMs <= nowMs() || slot.m_digest != digest)
        {
            return Answer::Unknown;
        }
        return slot.m_allowed ? Answer::Allowed : Answer::Refused;
    }

    uint64_t generation() const
    {
        const std::shared_lock lock(m_mutex);
        return m_generation;
    }

    void remember(const std::string& username, const std::string& password, const bool allowed,
                  const uint64_t generation)
    {
        if (!m_usable)
        {
            return;
        }

        const auto digest = tag(username, password);
        const std::scoped_lock lock(m_mutex);
        if (generation != m_generation)
            return;

        auto& slot = m_slots[index(digest)];
        slot.m_digest = digest;
        slot.m_allowed = allowed;
        slot.m_expiresAtMs = nowMs() + m_lifetimeMs.load(std::memory_order_relaxed);
    }

    /// Everything, because the store itself has been replaced.
    void forget()
    {
        const std::scoped_lock lock(m_mutex);
        ++m_generation;
        for (auto& slot: m_slots)
        {
            slot.m_expiresAtMs = 0;
        }
    }

private:
    /// SipHash-2-4 over the credentials under the per-process key: fast for the short inputs a
    /// CONNECT carries, keyed so a memory dump still yields no password or precomputed digest.
    using Digest = uint64_t;

    struct Slot
    {
        Digest  m_digest {};
        int64_t m_expiresAtMs {};
        bool    m_allowed {false};
    };

    static uint64_t read64(const unsigned char* bytes)
    {
        uint64_t value = 0;
        for (int index = 0; index < 8; ++index)
        {
            value |= static_cast<uint64_t>(bytes[index]) << (8 * index);
        }
        return value;
    }

    static uint64_t sipHash24(const unsigned char* key, const unsigned char* data, const size_t length)
    {
        const auto rotate = [](const uint64_t value, const int bits)
        {
            return (value << bits) | (value >> (64 - bits));
        };
        const auto k0 = read64(key);
        const auto k1 = read64(key + 8);
        auto v0 = 0x736f6d6570736575ULL ^ k0;
        auto v1 = 0x646f72616e646f6dULL ^ k1;
        auto v2 = 0x6c7967656e657261ULL ^ k0;
        auto v3 = 0x7465646279746573ULL ^ k1;
        const auto round = [&]()
        {
            v0 += v1; v1 = rotate(v1, 13); v1 ^= v0; v0 = rotate(v0, 32);
            v2 += v3; v3 = rotate(v3, 16); v3 ^= v2;
            v0 += v3; v3 = rotate(v3, 21); v3 ^= v0;
            v2 += v1; v1 = rotate(v1, 17); v1 ^= v2; v2 = rotate(v2, 32);
        };
        const auto* cursor = data;
        const auto* const end = data + (length & ~size_t {7});
        for (; cursor != end; cursor += 8)
        {
            const auto block = read64(cursor);
            v3 ^= block;
            round();
            round();
            v0 ^= block;
        }
        auto tail = static_cast<uint64_t>(length & 0xff) << 56;
        switch (length & 7)
        {
            case 7: tail |= static_cast<uint64_t>(cursor[6]) << 48; [[fallthrough]];
            case 6: tail |= static_cast<uint64_t>(cursor[5]) << 40; [[fallthrough]];
            case 5: tail |= static_cast<uint64_t>(cursor[4]) << 32; [[fallthrough]];
            case 4: tail |= static_cast<uint64_t>(cursor[3]) << 24; [[fallthrough]];
            case 3: tail |= static_cast<uint64_t>(cursor[2]) << 16; [[fallthrough]];
            case 2: tail |= static_cast<uint64_t>(cursor[1]) << 8; [[fallthrough]];
            case 1: tail |= static_cast<uint64_t>(cursor[0]);
            case 0: break;
        }
        v3 ^= tail;
        round();
        round();
        v0 ^= tail;
        v2 ^= 0xff;
        round();
        round();
        round();
        round();
        return v0 ^ v1 ^ v2 ^ v3;
    }

    /// Steady, not wall: a lifetime is a duration, and must not be lengthened or cut short by
    /// somebody correcting the clock.
    static int64_t nowMs()
    {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
    }

    Digest tag(const std::string& username, const std::string& password) const
    {
        // The separator matters: without it ("ab", "c") and ("a", "bc") are the same bytes, and one
        // account's password would answer for another's. Almost every name and password fit on the
        // stack; the heap path is only for unusually long credentials.
        const auto total = username.size() + password.size() + 1;
        if (total <= 256)
        {
            unsigned char material[256];
            std::memcpy(material, username.data(), username.size());
            material[username.size()] = 0;
            std::memcpy(material + username.size() + 1, password.data(), password.size());
            return sipHash24(m_key.data(), material, total);
        }
        std::vector<unsigned char> material;
        material.reserve(total);
        material.insert(material.end(), username.begin(), username.end());
        material.push_back(0);
        material.insert(material.end(), password.begin(), password.end());
        return sipHash24(m_key.data(), material.data(), material.size());
    }

    static size_t index(const Digest digest)
    {
        return static_cast<size_t>(digest) % slotCount;
    }

    static constexpr size_t  slotCount = 4096;
    /// How long an entry is kept, in milliseconds. Changed by lifetime(), read by remember().
    std::atomic<int64_t>     m_lifetimeMs {60000};

    mutable std::shared_mutex        m_mutex;
    uint64_t                         m_generation{0};
    std::array<Slot, slotCount>      m_slots {};
    std::array<unsigned char, 32>    m_key {};
    bool                             m_usable {true};
};

class UserDatabase : public xmq::XmqExtensionBase
{
public:
    using XmqExtensionBase::XmqExtensionBase;

    /**
     * @brief Opens a pool for these settings and proves it can actually be used.
     *
     * Returns the pool, or nullptr with `problem` filled in as something an administrator can act
     * on. Connecting is not enough to call a configuration good: a URI can name a server that
     * answers and a database that has never had the broker's tables put in it, and the two faults
     * need different repairs. So the probe is a real query against the real table.
     */
    std::shared_ptr<sptk::DatabaseConnectionPool> openFor(const std::string& uri,
                                                          const std::string& username,
                                                          const std::string& password,
                                                          std::string&       problem,
                                                          std::string&       shown,
                                                          int64_t&           accounts,
                                                          bool&              created) const
    {
        problem.clear();
        created = false;

        if (uri.empty())
        {
            // The broker gives the address; empty means it keeps its accounts somewhere this
            // extension cannot read, or it is older than the ABI that answers the question.
            problem = "The broker reports no account database, so there is nobody this could "
                      "authenticate.";
            return nullptr;
        }

        // The credentials are settings of their own rather than part of the URI, because only the
        // password is a secret: masking the whole URI would hide which server and which database
        // this is authenticating against, which is what somebody reading this screen came for.
        sptk::DatabaseConnectionString connection(uri.c_str());
        if (!username.empty())
        {
            connection.userName(username.c_str());
        }
        if (!password.empty())
        {
            connection.password(password.c_str());
        }

        // Without the password, and used for every message this extension writes about the
        // database. A connection string reaches a log the moment something goes wrong with it.
        shown = std::string(connection.toString(false));

        std::shared_ptr<sptk::DatabaseConnectionPool> pool;
        try
        {
            pool = std::make_shared<sptk::DatabaseConnectionPool>(connection.toString(true),
                                                                  static_cast<unsigned>(connections),
                                                                  connectionTimeout);
        }
        catch (const std::exception& exception)
        {
            // Three blocks with a blank line between: what failed, what the database said, what
            // to do about it. Run together they are a paragraph nobody finishes reading, and the
            // part that matters - the last one - is the part that gets skipped.
            problem = "Cannot open " + shown + ".\n\nThe database said: " +
                      std::string(exception.what()) +
                      "\n\nFor PostgreSQL and MySQL the database and the database account must "
                      "already exist. Only the tables in it are this extension's to create.";
            return nullptr;
        }

        // Asked by querying the table rather than by reading a catalogue: each of the three names
        // its catalogue differently, and a query that fails is the same answer with no dialect in
        // it. This is also the connection test - a server that is not there fails here.
        int64_t held = 0;
        std::string firstReason;
        if (!countAccounts(pool, held, firstReason))
        {
            if (!createTable(pool, std::string(connection.driverName().toLowerCase()), problem))
            {
                if (problem.empty())
                {
                    // The table is not there and creating it failed for a reason that is not about
                    // the table: the server never answered. Report that, not the missing table.
                    problem = "Cannot use " + shown + ".\n\nThe database said: " + firstReason +
                              "\n\nFor PostgreSQL and MySQL the database and the database account "
                              "must already exist. Only the tables in it are this extension's to "
                              "create.";
                }
                return nullptr;
            }

            if (!countAccounts(pool, held, problem))
            {
                problem = "Created xmq_user in " + shown +
                          " but still cannot read it.\n\nThe database said: " + problem;
                return nullptr;
            }

            // Said plainly, because an empty directory admits nobody and looks from the outside
            // exactly like a broken one. This extension does not invent an account to put in it:
            // a shipped password is a password everybody knows.
            created = true;
        }

        accounts = held;
        return pool;
    }

    /// Counts the accounts, or says why it could not. False means the table is not readable -
    /// which is the same answer for "no such table" and "no such server", told apart by the caller.
    static bool countAccounts(const std::shared_ptr<sptk::DatabaseConnectionPool>& pool,
                              int64_t& accounts, std::string& reason)
    {
        try
        {
            const sptk::AutoDatabaseConnection held(*pool);
            sptk::Query                        probe(held.connection(),
                                                     "SELECT count(*) AS accounts FROM xmq_user");
            probe.open();
            accounts = probe["accounts"].asInteger();
            probe.close();
            return true;
        }
        catch (const std::exception& exception)
        {
            reason = exception.what();
            return false;
        }
    }

    /// Creates this extension's own table. Its directory, its schema - the same reason an LDAP
    /// extension owns the directory it authenticates against and the broker never writes to it.
    ///
    /// The shape matches what the broker's own UserStore creates, so that the common configuration
    /// - this extension pointed at the database the broker already uses - finds the table already
    /// there and creates nothing. The broker creates its schema before extensions start, so in
    /// that configuration this never runs.
    static bool createTable(const std::shared_ptr<sptk::DatabaseConnectionPool>& pool,
                            const std::string& driver, std::string& problem)
    {
        problem.clear();
        const auto serial = serialColumn(driver, problem);
        if (serial.empty())
        {
            return false;
        }

        try
        {
            const sptk::AutoDatabaseConnection held(*pool);
            sptk::Query create(held.connection(),
                               "CREATE TABLE xmq_user ("
                               "  id         " + serial + ","
                               "  username   varchar(80) NOT NULL,"
                               "  password   varchar(255) NOT NULL,"
                               "  is_enabled int NOT NULL DEFAULT 1,"
                               "  revision   int NOT NULL DEFAULT 1,"
                               "  updated_at varchar(40),"
                               "  updated_by varchar(80),"
                               "  CONSTRAINT uq_xmq_user_username UNIQUE (username))" +
                                   tableSuffix(driver));
            create.exec();
            return true;
        }
        catch (const std::exception& exception)
        {
            if (problem.empty())
            {
                problem = "Could not create the xmq_user table.\n\nThe database said: " +
                          std::string(exception.what()) +
                          "\n\nThe database account this connects with has to be allowed to "
                          "create tables, or somebody has to create xmq_user by hand.";
            }
            return false;
        }
    }

    /**
     * @brief Copies the accounts of one store into another, and says how many.
     *
     * Only ever into a table this extension has just created, never into one that was already
     * there: a store somebody else populates - the shared one a cluster authenticates against -
     * must not quietly acquire this node's local accounts because a URI was edited.
     *
     * Ids are not copied. They are the new store's to assign, and the only thing pointing at them
     * is group membership, which this extension does not carry.
     */
    static bool importAccounts(const std::shared_ptr<sptk::DatabaseConnectionPool>& from,
                               const std::shared_ptr<sptk::DatabaseConnectionPool>& into,
                               int64_t& copied, std::string& problem)
    {
        copied = 0;
        problem.clear();
        if (from == nullptr)
        {
            return true; // nothing was open before this: a first start has no source to copy from
        }

        try
        {
            struct Account
            {
                std::string m_username;
                std::string m_password;
                int         m_enabled;
                std::string m_updatedAt;
                std::string m_updatedBy;
            };
            std::vector<Account> accounts;

            {
                const sptk::AutoDatabaseConnection held(*from);
                sptk::Query read(held.connection(),
                                 "SELECT username, password, is_enabled, updated_at, updated_by "
                                 "FROM xmq_user");
                read.open();
                while (!read.eof())
                {
                    accounts.push_back({.m_username = read["username"].asString().c_str(),
                                        .m_password = read["password"].asString().c_str(),
                                        .m_enabled = read["is_enabled"].asInteger(),
                                        .m_updatedAt = read["updated_at"].asString().c_str(),
                                        .m_updatedBy = read["updated_by"].asString().c_str()});
                    read.next();
                }
                read.close();
            }

            if (accounts.empty())
            {
                return true;
            }

            // One connection and one prepared statement for the lot: a store with a few thousand
            // accounts is copied while somebody is waiting for the screen to answer.
            const sptk::AutoDatabaseConnection held(*into);
            sptk::Query write(held.connection(),
                              "INSERT INTO xmq_user (username, password, is_enabled, revision, "
                              "updated_at, updated_by) "
                              "VALUES (:username, :password, :is_enabled, 1, :updated_at, :updated_by)");
            for (const auto& account: accounts)
            {
                write.param("username") = account.m_username.c_str();
                write.param("password") = account.m_password.c_str();
                write.param("is_enabled") = account.m_enabled;
                write.param("updated_at") = account.m_updatedAt.c_str();
                write.param("updated_by") = account.m_updatedBy.c_str();
                write.exec();
                ++copied;
            }
            return true;
        }
        catch (const std::exception& exception)
        {
            problem = "Could not copy the accounts across.\n\nThe database said: " +
                      std::string(exception.what());
            return false;
        }
    }

    /// One place that says what this is now authenticating against, because an empty directory and
    /// a broken one look the same from outside and only one of them is somebody's mistake.
    void announce(const std::string& shown, const int64_t accounts, const bool created)
    {
        if (created)
        {
            log(XMQ_LOG_WARNING,
                "created the xmq_user table in " + shown +
                    ", which holds no accounts - nothing can connect until accounts are added to "
                    "it. Point this at the database the broker itself uses to authenticate the "
                    "accounts on the Users screen");
            return;
        }
        log(XMQ_LOG_INFO, "authenticating against " + std::to_string(accounts) + " account(s) in " + shown);
    }

    bool start() override
    {
        // The library that got loaded, not the header this was compiled against. A soname guards
        // only the major version, so the two can differ - and when they do, the failure is a
        // mangled name or a changed structure layout, neither of which explains itself.
        if (const std::string loaded(sptk::libraryVersion()); loaded != VERSION)
        {
            log(XMQ_LOG_ERROR, "built against SPTK " + std::string(VERSION) + " but loaded SPTK " +
                                   loaded + "; rebuild this extension against the SPTK that is installed");
            return false;
        }

        std::string problem;
        std::string shown;
        int64_t     accounts = 0;
        bool        created = false;
        auto        pool = openFor(effectiveDatabaseUri(), setting("username"), setting("password"),
                                   problem, shown, accounts, created);
        if (pool == nullptr)
        {
            // Refusing to start beats running: an authentication extension with no database
            // abstains on every client, which looks exactly like working and is not.
            log(XMQ_LOG_ERROR, problem);
            return false;
        }

        m_unknownIsDenied.store(setting("unknown_user") != "abstain");
        m_cache.lifetime(passwordExpiration());
        {
            const std::scoped_lock lock(m_databaseLock);
            m_database = std::move(pool);
        }

        announce(shown, accounts, created);
        startPollingIfNeeded();
        return true;
    }

    /**
     * @brief Takes new settings while the broker runs, or refuses them and keeps what it had.
     *
     * The new database is opened and probed before anything is swapped, so a URI that names
     * nothing, an account that cannot log in, or a database with no schema is refused while the
     * old one is still authenticating. Refusing here is what makes the broker put the previous
     * values back, in memory and in the configuration file both.
     */
    /**
     * @brief Somebody saved an account or a membership in the interface.
     *
     * Just the cache. The store is the same store, opened on the same connection, and every answer
     * this extension has given about it may now be wrong - a password that was changed, an account
     * that was removed, a group somebody was taken out of. Dropping them costs one connection's
     * worth of work per client that reconnects, and keeping them costs an entry's lifetime of
     * admitting people who have been revoked.
     */
    void accountsChanged() override
    {
        m_cache.forget();
    }

    bool reload() override
    {
        std::string problem;
        std::string shown;
        int64_t     accounts = 0;
        bool        created = false;
        auto        pool = openFor(effectiveDatabaseUri(), setting("username"), setting("password"),
                                   problem, shown, accounts, created);
        if (pool == nullptr)
        {
            // The problem alone: the host puts "refused the new settings and keeps what it had"
            // in front of it when it reports the refusal to the interface.
            log(XMQ_LOG_ERROR, problem);
            return false;
        }

        // A store this extension has just made is empty, and an operator moving from the default
        // SQLite file to a real server means to take their accounts with them - losing them is
        // never what a changed URI was asking for. Copied here rather than at start(), because
        // this is the one moment both stores are open and both are this extension's own.
        int64_t copied = 0;
        if (created)
        {
            std::shared_ptr<sptk::DatabaseConnectionPool> previous;
            {
                const std::scoped_lock lock(m_databaseLock);
                previous = m_database;
            }

            if (std::string trouble; !importAccounts(previous, pool, copied, trouble))
            {
                // Refused rather than half-applied: the new store now holds some of the accounts
                // and the old one still holds all of them, so keeping the old one is the state
                // that can be reasoned about.
                log(XMQ_LOG_ERROR, trouble);
                return false;
            }
        }

        // Only the choice of what to answer for an unknown name can change without a database
        // behind it, and it changes with the rest or not at all.
        m_unknownIsDenied.store(setting("unknown_user") != "abstain");
        m_cache.lifetime(passwordExpiration());
        {
            const std::scoped_lock lock(m_databaseLock);
            m_database = std::move(pool);
            m_cache.forget();
        }

        // Changed from a local file to a shared database, or the other way: polling
        // follows, restarted from the new URI.
        stopPolling();
        startPollingIfNeeded();

        if (copied > 0)
        {
            log(XMQ_LOG_INFO, "copied " + std::to_string(copied) + " account(s) into " + shown);
            announce(shown, copied, false);
            return true;
        }

        announce(shown, accounts, created);
        return true;
    }

    bool stop() override
    {
        stopPolling();
        log(XMQ_LOG_INFO, "admitted " + std::to_string(m_admitted) + ", refused " +
                              std::to_string(m_refused) + " connection(s)");
        const std::scoped_lock lock(m_databaseLock);
        m_database.reset();
        return true;
    }

    xmq_auth_decision authenticate(const xmq_auth_request& request) override
    {
        const auto username = std::string(xmq::view(request.username));

        // Whether a client with no name may connect is the broker's policy and is configured there.
        // Answering it here would put the same decision in two places.
        if (username.empty())
        {
            return XMQ_AUTH_NOT_HANDLED;
        }

        // Asked before anything is locked or queried. A hit costs one HMAC where a miss costs a SQL
        // round trip and a KDF, and this runs on the broker's connect path.
        const auto password = std::string(xmq::view(request.password));
        switch (m_cache.look(username, password))
        {
            case VerificationCache::Answer::Allowed:
                ++m_admitted;
                return XMQ_AUTH_ALLOW;
            case VerificationCache::Answer::Refused:
                ++m_refused;
                return XMQ_AUTH_DENY;
            case VerificationCache::Answer::Unknown:
                break;
        }

        // Copied under the lock and used outside it, so a reload() that swaps the pool mid-query
        // cannot pull it out from under this call: the pool stays alive as long as this reference.
        std::shared_ptr<sptk::DatabaseConnectionPool> database;
        uint64_t generation;
        {
            const std::scoped_lock lock(m_databaseLock);
            database = m_database;
            generation = m_cache.generation();
        }
        if (database == nullptr)
        {
            return XMQ_AUTH_SUBSYSTEM_ERROR;
        }

        std::string verifier;
        bool        enabled = false;
        try
        {
            const sptk::AutoDatabaseConnection connection(*database);
            sptk::Query                        query(connection.connection(),
                                                     "SELECT password, is_enabled FROM xmq_user WHERE username = :username");
            query.param("username") = username.c_str();
            query.open();

            if (query.eof())
            {
                query.close();
                ++m_refused;
                // Not remembered. "Abstain" is not a decision this extension owns, and an unknown
                // name is the one case where an account appearing a second later must be seen.
                return m_unknownIsDenied.load() ? XMQ_AUTH_DENY : XMQ_AUTH_NOT_HANDLED;
            }

            verifier = query["password"].asString().c_str();
            enabled = query["is_enabled"].asInteger() != 0;
            query.close();
        }
        catch (const std::exception& exception)
        {
            // Two failures arrive here looking alike and needing different repairs: a database that
            // cannot be reached, and a pool with no connection left to lend. The pool knows its own
            // size, so it is asked instead of the message being guessed at - "Failed to create
            // database connection" sent more than one person looking at a server that was healthy.
            // Said every time rather than once: an outage that leaves one line in a log an hour ago
            // is an outage nobody connects to the symptom.
            const auto available = database->availableConnections();
            const auto total = database->totalConnections();
            log(XMQ_LOG_ERROR, std::string("user database unreachable: ") + exception.what() +
                                   " (" + std::to_string(available) + " of " + std::to_string(total) +
                                   " pooled connection(s) free; " + std::to_string(connections) +
                                   " is the pool size)");
            return XMQ_AUTH_SUBSYSTEM_ERROR;
        }

        // An account with no password is one whose password has never been set. Nothing may be
        // authenticated against it - least of all an empty password, which is what a client that
        // sent none arrives with.
        if (!enabled || verifier.empty() || !verify(password, verifier))
        {
            ++m_refused;
            m_cache.remember(username, password, false, generation);
            return XMQ_AUTH_DENY;
        }

        ++m_admitted;
        m_cache.remember(username, password, true, generation);
        return XMQ_AUTH_ALLOW;
    }

    /// ABI 1.9: cache-only answer on the receive worker, for verification-cache hits.
    ///
    /// A hit costs one HMAC; a miss costs a SQL round trip and a KDF, and belongs on the
    /// authentication thread. Answer NOT_HANDLED when the cache does not know, so the broker
    /// falls through to the asynchronous authenticate() path.
    xmq_auth_decision authenticateInline(const xmq_auth_request& request) override
    {
        const auto username = std::string(xmq::view(request.username));
        if (username.empty())
        {
            return XMQ_AUTH_NOT_HANDLED;
        }

        const auto password = std::string(xmq::view(request.password));
        switch (m_cache.look(username, password))
        {
            case VerificationCache::Answer::Allowed:
                ++m_admitted;
                return XMQ_AUTH_ALLOW;
            case VerificationCache::Answer::Refused:
                ++m_refused;
                return XMQ_AUTH_DENY;
            case VerificationCache::Answer::Unknown:
                return XMQ_AUTH_NOT_HANDLED;
        }
        return XMQ_AUTH_NOT_HANDLED;
    }

/// @brief Polls xmq_store_version in the shared database for changes made by another node.
    ///
    /// The version is bumped every time an account is added, modified, or removed. A version
    /// that went up means another node sharing this database has changed what this extension
    /// caches, so the cache is dropped.
    ///
    /// This runs on its own thread, with its own database connection, separate from the
    /// authentication pool. The broker's own control path calls accountsChanged() too; this is
    /// the fallback for standalone nodes that share a database with no cluster links.
    void pollVersionChanges()
    {
        const auto interval = std::chrono::seconds(std::max(1, pollInterval()));
        const auto dbUri = std::string(effectiveDatabaseUri());

        // One connection, kept between polls. Opening a pool for every poll meant a full PostgreSQL
        // handshake every few seconds - a new backend each time on the server, twelve a minute, for
        // a check that reads one integer. It is dropped and reopened only when a poll fails, so a
        // server restart costs one reconnection rather than one per interval.
        std::shared_ptr<sptk::DatabaseConnectionPool> pollPool;

        while (!m_stopPolling.load(std::memory_order_acquire))
        {
            std::unique_lock lock(m_pollingMutex);
            // stop() wakes this wait instead of joining a thread that may be asleep for the
            // entire polling interval.
            if (m_pollingCondition.wait_for(lock, interval,
                                            [this] { return m_stopPolling.load(std::memory_order_acquire); }))
            {
                break;
            }
            lock.unlock();

            // One read, on the connection the poller keeps.
            try
            {
                if (!pollPool)
                {
                    pollPool = std::make_shared<sptk::DatabaseConnectionPool>(dbUri, 1, connectionTimeout);
                }
                const sptk::AutoDatabaseConnection held(*pollPool);
                sptk::Query query(held.connection(), "SELECT version FROM xmq_store_version");
                query.open();
                const auto version = query.eof() ? 0 : query[uint32_t {0}].asInt64();
                query.close();

                const auto previous = m_lastDatabaseVersion.exchange(version);
                if (version > previous)
                {
                    log(XMQ_LOG_INFO, std::string("database version changed from ") +
                                          std::to_string(previous) + " to " +
                                          std::to_string(version) + "; clearing cache");
                    m_cache.forget();
                }
            }
            catch (const std::exception& exception)
            {
                // Lost connectivity or a database that has no version table yet. Either way, there
                // is nothing to poll and no cached answer to distrust - the next authentication
                // will find out by itself. The pool goes with the failure: a connection the server
                // has closed would fail every poll from now on.
                pollPool.reset();
                log(XMQ_LOG_DEBUG, std::string("version poll skipped: ") + exception.what());
            }
        }
    }

    /// @brief Seconds between polls of xmq_store_version, from the extension settings.
    int pollInterval() const
    {
        const auto value = setting("poll_interval");
        if (value.empty())
        {
            return 5;
        }
        return std::max(1, std::atoi(value.c_str()));
    }

    /// @brief How long a verified password is remembered, from the password expiration setting.
    ///
    /// This is what keeps a burst of connections from becoming a burst of database reads: an
    /// account is loaded at most once per interval. Zero means no caching at all.
    std::chrono::milliseconds passwordExpiration() const
    {
        const auto value = setting("password_expiration");
        const auto seconds = value.empty() ? passwordExpirationDefaultSeconds : std::atoi(value.c_str());
        return std::chrono::seconds(std::max(0, seconds));
    }

    /// @brief Whether the configured database URI names a shared database.
    ///
    /// SQLite is local to the filesystem and cannot be shared between nodes, so polling
    /// it for changes made elsewhere is pointless. PostgreSQL and MySQL can be shared.
    static bool isSharedDatabase(const std::string_view uri)
    {
        return !uri.starts_with("sqlite3://");
    }

    /// @brief The database URI this extension actually uses.
    ///
    /// When the administrator gave one on the Extensions page, it is here; otherwise the
    /// broker's own authentication.database_uri is the answer. Kept separate so the two
    /// cannot disagree — the broker's own setting is the fallback, not a second source.
    std::string effectiveDatabaseUri() const
    {
        const auto own = setting("database_uri");
        if (!own.empty())
        {
            return own;
        }
        return userDatabaseUri();
    }

    void startPollingIfNeeded()
    {
        const auto uri = effectiveDatabaseUri();
        if (uri.empty() || !isSharedDatabase(uri))
        {
            return;
        }
        const auto interval = pollInterval();
        if (interval <= 0)
        {
            return;
        }

        log(XMQ_LOG_INFO, std::string("polling database version every ") +
                              std::to_string(interval) + " seconds for changes by other nodes");
        m_stopPolling.store(false, std::memory_order_release);
        m_pollThread = std::thread(&UserDatabase::pollVersionChanges, this);
    }

    void stopPolling()
    {
        if (!m_pollThread.joinable())
        {
            return;
        }
        m_stopPolling.store(true, std::memory_order_release);
        m_pollingCondition.notify_all();
        m_pollThread.join();
    }

private:
    // reload() replaces the pool while authenticate() is running on the broker's threads - the
    // host does not quiesce an extension to reconfigure it. The lock is held only long enough to
    // copy the pointer, and against PBKDF2 and a SQL round trip it does not show.
    VerificationCache                             m_cache;
    mutable std::mutex                            m_databaseLock;
    std::shared_ptr<sptk::DatabaseConnectionPool> m_database;
    std::atomic<bool>                             m_unknownIsDenied {true};
    uint64_t                                      m_admitted {0};
    uint64_t                                      m_refused {0};
    std::atomic<bool>                             m_stopPolling {false};
    std::mutex                                    m_pollingMutex;
    std::condition_variable                       m_pollingCondition;
    std::thread                                   m_pollThread;
    std::atomic<int64_t>                          m_lastDatabaseVersion {0};
};

} // namespace

/// What this takes, so the interface can offer a form instead of a bare key/value box - and so a
/// wrong value is refused before it reaches here rather than at the next start.
const xmq_setting userDatabaseSettings[] {
    // No database URI here. The broker gives it, through the ABI: these are the accounts the Users
    // screen edits, and the interface writes to the broker's address. A copy of that address in
    // this extension's own settings could be pointed elsewhere, and then every account added in
    // the interface would be saved, listed, and admit nobody - with no error on either side to say
    // so. The credentials stay, because they are this extension's account in that database and not
    // its address.
    {.name = "database_uri",
     .label = "Database URI",
     .description = "The database that holds user accounts. Same as the one given on the "
                    "Initial Setup page. Changing it on a running server copies the accounts "
                    "across to the new database, creating the tables if they are not there. "
                    "Format: sqlite3://localhost/path, postgresql://user:pass@host/db, or "
                    "mysql://user:pass@host/db",
     .type = XMQ_SETTING_STRING,
     .default_value = nullptr,
     .choices = nullptr,
     .required = 0},

    {.name = "username",
     .label = "Database user",
     .description = "The account this extension opens the database with - not an MQTT client. "
                    "Leave empty for SQLite, which has no users",
     .type = XMQ_SETTING_STRING,
     .default_value = nullptr,
     .choices = nullptr,
     .required = 0},

    {.name = "password",
     .label = "Database password",
     .description = "The password for that database user. SECRET, so the interface masks it and "
                    "the broker keeps it out of the log - including the log line that names the "
                    "database when a connection fails",
     .type = XMQ_SETTING_SECRET,
     .default_value = nullptr,
     .choices = nullptr,
     .required = 0},

    {.name = "unknown_user",
     .label = "Client name not in the database",
     .description = "Deny the connection, because this extension is the account database - or "
                    "abstain, so that another authenticator beside it, such as a directory, gets "
                    "to answer for names this database has never held",
     .type = XMQ_SETTING_CHOICE,
     .default_value = "deny",
     .choices = "deny,abstain",
     .required = 0},

    {.name = "poll_interval",
     .label = "Version poll interval (seconds)",
     .description = "How often to check the xmq_store_version table for changes made by another "
                    "node sharing this database. Only used with PostgreSQL/MySQL, not SQLite. "
                    "Default 5; set to 0 to disable polling entirely.",
     .type = XMQ_SETTING_INTEGER,
     .default_value = "5",
     .choices = nullptr,
     .required = 0},

    {.name = "password_expiration",
     .label = "Password expiration (seconds)",
     .description = "How long a verified password is remembered before the account is read from "
                    "the database again. Every connection inside that window is answered from "
                    "memory, so a burst of clients costs one database read and not one each. It is "
                    "also the longest an account changed in the database can keep working here: "
                    "the broker is not told about edits made by another node until this expires. "
                    "Default 60; set to 0 to read the account for every connection.",
     .type = XMQ_SETTING_INTEGER,
     .default_value = "60",
     .choices = nullptr,
     .required = 0}};

XMQ_DEFINE_EXTENSION_DESCRIBED(UserDatabase, "user-database", "1.0", XMQ_CAP_AUTHENTICATOR,
                               "Authenticates MQTT clients against the broker's SQL user database",
                               userDatabaseSettings, "authentication")
