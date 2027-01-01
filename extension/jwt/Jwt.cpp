/*
╔══════════════════════════════════════════════════════════════════════════════╗
║                       XMQ Message QUEUE                                      ║
╟──────────────────────────────────────────────────────────────────────────────╢
║  copyright            © 1999-2026 by Alexey Parshin                          ║
║  email                alexeyp@gmail.com                                      ║
╟──────────────────────────────────────────────────────────────────────────────╢
║  This Source Code Form is subject to the terms of the Mozilla Public         ║
║  License, v. 2.0. If a copy of the MPL was not distributed with this         ║
║  file, You can obtain one at https://mozilla.org/MPL/2.0/.                   ║
╚══════════════════════════════════════════════════════════════════════════════╝
*/

/**
 * @file Jwt.cpp
 * @brief Authentication with a JSON Web Token presented as the MQTT password.
 *
 * The broker needs no directory for this: the token carries a signature the extension can check by
 * itself, and the claims say who the client is and what it may be. A client that already holds a
 * token from the customer's identity provider connects without another round trip, and the broker
 * trusts the issuer exactly as far as the signature and the claims go.
 *
 * Three algorithms are accepted: HS256 with a shared secret, RS256 with an RSA public key, and
 * ES256 with a P-256 public key. The key is either configured directly or fetched from the issuer's
 * JWKS endpoint, which is what lets a provider rotate its signing key without the broker being
 * reconfigured.
 *
 * The password is where the token goes, because MQTT has no field of its own for one. A password
 * that is not three dot-separated base64url parts is somebody else's business: the extension
 * answers NOT_HANDLED and the chain carries on, so local accounts keep working beside it.
 *
 * Claim names are configurable, and a claim may be a dotted path ("realm_access.roles"), because
 * providers disagree about where they put groups. A group claim may be a string or an array.
 */

#include "JwtVerify.h"

#include "extension/XmqExtension.h"
#include <openssl/hmac.h>
#include <openssl/rand.h>
#include <sptk5/net/HttpConnect.h>
#include <sptk5/net/SSLSocket.h>
#include <sptk5/net/URL.h>
#include <sptk5/Strings.h>

#ifndef _WIN32
#include <sys/socket.h>
#else
#ifdef max
#undef max
#endif
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <ctime>
#include <fstream>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

// ---------------------------------------------------------------------------------------------
// Configuration.
// ---------------------------------------------------------------------------------------------

/// How long a fetched key set is trusted before it is fetched again. Long enough that a CONNECT
/// never waits for it, short enough that a provider's rotation is noticed without a restart; a
/// token naming a key the set does not hold refreshes it at once.
constexpr int keySetLifetimeSeconds = 300;

struct Mapping
{
    std::string claimValue;
    std::string group;
};

struct Config
{
    std::string          algorithm{"RS256"};
    std::string          secret;
    std::string          publicKeyPem;
    std::string          jwksUrl;
    std::string          jwksCaFile;
    std::string          issuer;
    std::string          audience;
    std::string          usernameClaim{"preferred_username"};
    std::string          groupsClaim{"groups"};
    std::string          prefix;
    std::vector<Mapping> mappings;
    int                  skewSeconds{30};
    int                  timeoutSeconds{5};
    int                  cacheSeconds{60};
    int                  negativeCacheSeconds{10};
    size_t               cacheEntries{4096};
    int                  recheckSeconds{0};
    std::string          introspectionUrl;
    std::string          introspectionCaFile;
    std::string          introspectionClientId;
    std::string          introspectionClientSecret;
    std::string          denyListFile;
};

/// "claim value => XMQ group" per line, the same shape the LDAP extension uses for directory
/// groups: the left side is what the token says, the right side is what Permissions already knows.
std::vector<Mapping> parseMappings(const std::string& text)
{
    std::vector<Mapping> mappings;
    const sptk::Strings lines(sptk::String(text), "\n");
    for (const auto& line : lines)
    {
        const auto separator = line.find("=>");
        if (separator == std::string::npos)
        {
            continue;
        }
        const auto claimValue = sptk::String(line.substr(0, separator)).trim();
        const auto group = sptk::String(line.substr(separator + 2)).trim();
        if (!claimValue.empty() && !group.empty())
        {
            mappings.push_back({claimValue, group});
        }
    }
    return mappings;
}

void validate(const Config& config)
{
    if (config.algorithm != "HS256" && config.algorithm != "RS256" && config.algorithm != "ES256")
        throw std::runtime_error("JWT algorithm must be HS256, RS256 or ES256");
    if (config.issuer.empty())
        throw std::runtime_error("JWT issuer is required: without it any token signed by these keys "
            "would be accepted from anywhere");
    if (config.usernameClaim.empty())
        throw std::runtime_error("JWT username_claim must not be empty");
    if (config.algorithm == "HS256")
    {
        if (config.secret.empty())
            throw std::runtime_error("JWT HS256 needs a shared secret");
        if (!config.jwksUrl.empty() || !config.publicKeyPem.empty())
            throw std::runtime_error("JWT HS256 uses the shared secret alone: clear public_key and jwks_url");
    }
    else
    {
        if (!config.secret.empty())
            throw std::runtime_error("JWT HS256 uses the shared secret alone: clear public_key and jwks_url");
        if (config.publicKeyPem.empty() && config.jwksUrl.empty())
            throw std::runtime_error("JWT RS256/ES256 needs either public_key or jwks_url");
        if (!config.publicKeyPem.empty() && !config.jwksUrl.empty())
            throw std::runtime_error("JWT takes its key from public_key or jwks_url, not both");
        if (!config.jwksUrl.empty() &&
            (!config.jwksUrl.starts_with("https://") && !config.jwksUrl.starts_with("http://")))
            throw std::runtime_error("JWT jwks_url must be an https:// URL");
    }
    if (!config.introspectionUrl.empty() &&
        (!config.introspectionUrl.starts_with("https://") &&
         !config.introspectionUrl.starts_with("http://")))
        throw std::runtime_error("JWT introspection_url must be an https:// URL");
    if (config.recheckSeconds < 0 || config.recheckSeconds > 86400)
        throw std::runtime_error("JWT recheck_seconds must be an integer from 0 to 86400");
}

/// Plain HTTP is refused except on loopback, where it cannot be intercepted from another machine
/// and where a local test stand lives. Everything else has to be TLS with a verified certificate.
bool plainHttpAllowed(const std::string& url)
{
    try
    {
        const sptk::URL parsed(url);
        if (parsed.protocol() != "http")
            return parsed.protocol() == "https";
        const auto [host, port] = parsed.hostAndPort();
        return parsed.username().empty() && parsed.password().empty() &&
               (host == "localhost" || host == "127.0.0.1" || host == "::1");
    }
    catch (const std::exception&)
    {
        return false;
    }
}

/// Keep ordinary MQTT passwords in the rest of the authenticator chain. Actual token parsing,
/// base64url validation and signature verification are delegated to SPTK::JWT.
bool hasJwtShape(const std::string_view password)
{
    const auto first = password.find('.');
    const auto second = first == std::string_view::npos ? first : password.find('.', first + 1);
    return first != std::string_view::npos && first != 0 && second != std::string_view::npos &&
           second != first + 1 && password.find('.', second + 1) == std::string_view::npos;
}

// ---------------------------------------------------------------------------------------------
// The issuer's key set, fetched and kept for a while: a CONNECT must not wait for a key fetch, and
// a provider rotating its key must be noticed without a restart.
// ---------------------------------------------------------------------------------------------

struct KeySet
{
    std::vector<Jwk>  keys;
    Clock::time_point fetched;
};

/// SPTK owns HTTP framing, bounded reads and verified TLS. Name resolution is synchronous in SPTK:
/// time spent there counts against the budget, but cannot itself be interrupted by this deadline.
std::optional<std::string> httpRequest(const std::string& url, const std::string& caFile,
                                       const int timeoutSeconds, const std::string& method,
                                       const std::string& contentType, const std::string& requestBody,
                                       const sptk::HttpConnect::Authorization* authorization,
                                       std::string& error)
{
    error.clear();
    try
    {
        if (timeoutSeconds <= 0)
            throw std::runtime_error("invalid HTTP timeout");
        const sptk::URL parsed(url);
        const auto scheme = parsed.protocol();
        if (scheme != "https" && scheme != "http")
            throw std::runtime_error("URL must use HTTP or HTTPS");
        auto [host, port] = parsed.hostAndPort();
        if (host.empty() || !parsed.username().empty() || !parsed.password().empty())
            throw std::runtime_error("URL requires a host without credentials");
        if (host.find(':') != std::string::npos)
            throw std::runtime_error("IPv6 is not supported by SPTK TCP connect");
        if (port == 0)
            port = scheme == "https" ? 443 : 80;
        if (!plainHttpAllowed(url))
            throw std::runtime_error("URL must use HTTPS outside loopback");
        const auto path = parsed.requestTarget();

        const auto deadline = Clock::now() + std::chrono::seconds(timeoutSeconds);
        const auto remaining = [&]()
        {
            const auto time = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now());
            if (time.count() <= 0)
                throw std::runtime_error("HTTP request deadline exceeded");
            return time;
        };
        std::shared_ptr<sptk::TCPSocket> socket;
        if (scheme == "https")
        {
            auto tls = std::make_shared<sptk::SSLSocket>();
            tls->configureClientVerification(sptk::String(host), sptk::String(caFile));
            socket = std::move(tls);
        }
        else
            socket = std::make_shared<sptk::TCPSocket>();
        socket->open(sptk::Host(host, static_cast<uint16_t>(port)),
                     sptk::Socket::OpenMode::CONNECT, false, remaining());
        sptk::HttpConnect request(socket);
        request.setResponseLimits(64 * 1024, 4 * 1024 * 1024);
        request.requestHeaders()["Accept"] = "application/json";
        request.requestHeaders()["Accept-Encoding"] = "identity";
        request.requestHeaders()["Connection"] = "close";
        if (!contentType.empty())
            request.requestHeaders()["Content-Type"] = contentType;
        sptk::Buffer output;
        int status = 0;
        if (method == "POST")
        {
            sptk::Buffer body;
            if (!requestBody.empty())
                body.append(requestBody.data(), requestBody.size());
            status = request.cmd_post(sptk::String(path), sptk::HttpParams(), body, output,
                                      sptk::Strings(), authorization, remaining());
        }
        else
        {
            status = request.cmd_get(sptk::String(path), sptk::HttpParams(), output,
                                     authorization, remaining());
        }
        socket->close();
        if (status != 200)
            throw std::runtime_error("HTTP endpoint answered HTTP " + std::to_string(status));
        return output.bytes() ? std::string(output.c_str(), output.bytes()) : std::string{};
    }
    catch (const std::exception& exception)
    {
        error = exception.what();
        return std::nullopt;
    }
}

std::optional<std::string> httpsGet(const std::string& url, const std::string& caFile,
                                    const int timeoutSeconds, std::string& error)
{
    return httpRequest(url, caFile, timeoutSeconds, "GET", "", "", nullptr, error);
}

/// True when the configured deny-list file names this token. The file is read on every check so
/// an operator can revoke a token by appending a line without reloading the extension.
bool tokenDenied(const Config& config, const std::string& token, bool& denied, std::string& error)
{
    denied = false;
    if (config.denyListFile.empty())
        return true;
    std::ifstream input(config.denyListFile);
    if (!input)
    {
        error = "deny_list_file '" + config.denyListFile + "' could not be read";
        return false;
    }
    std::string line;
    while (std::getline(input, line))
    {
        const auto first = line.find_first_not_of(" \t\r");
        if (first == std::string::npos || line[first] == '#')
            continue;
        const auto last = line.find_last_not_of(" \t\r");
        const auto entry = line.substr(first, last - first + 1);
        if (entry == token)
        {
            denied = true;
            return true;
        }
    }
    return true;
}

/// Ask an RFC 7662 introspection endpoint whether the token is still active. A transport or
/// malformed answer is an error (fail closed), not an inactive verdict: the caller turns an error
/// into SUBSYSTEM_ERROR the same way a JWKS outage is handled.
bool introspectToken(const Config& config, const std::string& token, bool& active, std::string& error)
{
    active = false;
    if (config.introspectionUrl.empty())
        return true;
    const auto caFile = config.introspectionCaFile.empty() ? config.jwksCaFile : config.introspectionCaFile;
    std::optional<sptk::HttpConnect::BasicAuthorization> authorization;
    if (!config.introspectionClientId.empty())
        authorization.emplace(sptk::String(config.introspectionClientId.c_str()),
                              sptk::String(config.introspectionClientSecret.c_str()));
    const auto body = "token=" + token + "&token_type_hint=access_token";
    const auto answer = httpRequest(config.introspectionUrl, caFile, config.timeoutSeconds, "POST",
                                    "application/x-www-form-urlencoded", body,
                                    authorization ? &*authorization : nullptr, error);
    if (!answer)
        return false;
    sptk::xdoc::Document document;
    try
    {
        document.load(sptk::Buffer(*answer));
    }
    catch (const std::exception&)
    {
        error = "the introspection answer is not valid JSON";
        return false;
    }
    if (document.root()->type() != sptk::xdoc::Node::Type::Object)
    {
        error = "the introspection answer is not a JSON object";
        return false;
    }
    const auto activeNode = document.root()->findFirst("active");
    if (!activeNode)
    {
        error = "the introspection answer has no active field";
        return false;
    }
    active = activeNode->getBoolean();
    return true;
}

class XmqJwksProvider
{
public:
    void configure(const int lifetimeSeconds)
    {
        const std::scoped_lock lock(m_mutex);
        m_lifetime = std::chrono::seconds(std::max(1, lifetimeSeconds));
        m_keys.reset();
    }

    void clear()
    {
        const std::scoped_lock lock(m_mutex);
        m_keys.reset();
    }

    /// The key for a token, refetched when the set has aged out or when a key id is not in it.
    /// `error` is filled when the set could not be obtained at all, which is an outage rather than
    /// a refusal.
    PkeyPtr key(const Config& config, const std::string& algorithm, const std::string& keyId,
                std::string&  error)
    {
        // A configured key is the whole set and has no id to match: the token's kid is not ours
        // to check against a key the operator pasted in.
        const auto wanted = config.publicKeyPem.empty() ? keyId : std::string{};
        {
            const std::scoped_lock lock(m_mutex);
            if (m_keys && Clock::now() - m_keys->fetched < m_lifetime)
            {
                if (auto found = select(*m_keys, algorithm, wanted); found)
                {
                    return found;
                }
            }
        }
        if (!refresh(config, error))
        {
            return {};
        }
        const std::scoped_lock lock(m_mutex);
        if (!m_keys)
        {
            error = "the JWKS answer holds no usable key";
            return {};
        }
        auto found = select(*m_keys, algorithm, wanted);
        if (!found)
        {
            error = "no key in the JWKS matches this token";
        }
        return found;
    }

private:
    static PkeyPtr select(const KeySet& set, const std::string& algorithm, const std::string& keyId)
    {
        for (const auto& jwk: set.keys)
        {
            if (!keyId.empty() && jwk.keyId != keyId)
            {
                continue;
            }
            if (!jwk.algorithm.empty() && jwk.algorithm != algorithm)
            {
                continue;
            }
            if (jwk.key)
            {
                return jwk.key;
            }
        }
        return {};
    }

    bool refresh(const Config& config, std::string& error)
    {
        if (!config.publicKeyPem.empty())
        {
            // A configured key needs no network: it is the whole set.
            const auto key = XmqJwkCodec::publicKeyFromPem(config.publicKeyPem);
            if (!key)
            {
                error = "the configured public key could not be read";
                return false;
            }
            const std::scoped_lock lock(m_mutex);
            m_keys = KeySet{{Jwk{"", config.algorithm, key}}, Clock::now()};
            return true;
        }
        std::string transportError;
        const auto  body = httpsGet(config.jwksUrl, config.jwksCaFile, config.timeoutSeconds,
                                   transportError);
        if (!body)
        {
            error = transportError;
            return false;
        }
        sptk::xdoc::Document document;
        try
        {
            document.load(sptk::Buffer(*body));
        }
        catch (const std::exception&)
        {
            error = "the JWKS answer is not valid JSON";
            return false;
        }
        if (document.root()->type() != sptk::xdoc::Node::Type::Object)
        {
            error = "the JWKS answer is not a JSON object";
            return false;
        }
        auto keys = XmqJwkCodec::keysFromJwks(document.root());
        if (keys.empty())
        {
            error = "the JWKS answer holds no signing keys";
            return false;
        }
        const std::scoped_lock lock(m_mutex);
        m_keys = KeySet{std::move(keys), Clock::now()};
        return true;
    }

    std::mutex            m_mutex;
    std::chrono::seconds  m_lifetime{300};
    std::optional<KeySet> m_keys;
};

// ---------------------------------------------------------------------------------------------
// Decisions, remembered for the same reason the LDAP extension remembers them: every CONNECT would
// otherwise repeat work whose answer cannot have changed in the last minute.
// ---------------------------------------------------------------------------------------------

struct CacheEntry
{
    Clock::time_point        expires;
    xmq_auth_decision        decision;
    std::vector<std::string> groups;
};

class XmqDecisionCache
{
public:
    void configure(const int positives, const int negatives, const size_t maxEntries)
    {
        const std::scoped_lock lock(m_mutex);
        m_positive = std::chrono::seconds(std::max(0, positives));
        m_negative = std::chrono::seconds(std::max(0, negatives));
        m_maxEntries = std::max<size_t>(1, maxEntries);
        m_entries.clear();
        m_order.clear();
    }

    bool find(const std::string& key, xmq_auth_decision& decision, std::vector<std::string>& groups)
    {
        const std::scoped_lock lock(m_mutex);
        const auto             found = m_entries.find(key);
        if (found == m_entries.end())
        {
            return false;
        }
        if (found->second.expires <= Clock::now() ||
            (found->second.tokenExpiry && *found->second.tokenExpiry <=
                static_cast<int64_t>(std::time(nullptr)) - found->second.skew))
        {
            m_order.erase(found->second.order);
            m_entries.erase(found);
            return false;
        }
        m_order.splice(m_order.begin(), m_order, found->second.order);
        decision = found->second.decision;
        groups = found->second.groups;
        return true;
    }

    /// An outage is never stored: it must not become a remembered answer in either direction.
    void store(const std::string&              key, const xmq_auth_decision decision,
               const std::vector<std::string>& groups, std::optional<int64_t> tokenExpiry = {},
               int skew = 0)
    {
        if (decision == XMQ_AUTH_SUBSYSTEM_ERROR)
        {
            return;
        }
        const std::scoped_lock lock(m_mutex);
        const auto lifetime = decision == XMQ_AUTH_ALLOW ? m_positive : m_negative;
        if (lifetime.count() == 0)
        {
            return;
        }
        const auto             now = Clock::now();
        for (auto entry = m_entries.begin(); entry != m_entries.end();)
        {
            if (entry->second.expires <= now)
            {
                m_order.erase(entry->second.order);
                entry = m_entries.erase(entry);
            }
            else
            {
                ++entry;
            }
        }
        if (const auto existing = m_entries.find(key); existing != m_entries.end())
        {
            m_order.erase(existing->second.order);
            m_entries.erase(existing);
        }
        if (m_entries.size() >= m_maxEntries)
        {
            m_entries.erase(m_order.back());
            m_order.pop_back();
        }
        m_order.push_front(key);
        m_entries.emplace(key, Entry{now + lifetime, decision, groups, m_order.begin(), tokenExpiry, skew});
    }

private:
    struct Entry
    {
        Clock::time_point                expires;
        xmq_auth_decision                decision;
        std::vector<std::string>         groups;
        std::list<std::string>::iterator order;
        std::optional<int64_t>           tokenExpiry;
        int                             skew;
    };

    std::mutex                             m_mutex;
    std::unordered_map<std::string, Entry> m_entries;
    std::list<std::string>                 m_order;
    std::chrono::seconds                   m_positive{60};
    std::chrono::seconds                   m_negative{10};
    size_t                                 m_maxEntries{4096};
};

/// A decision is keyed by the presented identity and a keyed hash of the token: the cache never
/// holds the credential itself, a restarted broker shares no keys with the previous process, and a
/// token tried under another name misses instead of reusing the answer for the first name.
class XmqCredentialKey final
{
public:
static std::string make(const std::array<unsigned char, 32>& salt, const std::string_view username,
                        const std::string&                   token)
{
    if (std::all_of(salt.begin(), salt.end(), [](const auto byte) { return byte == 0; }))
    {
        return {};
    }
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int  length = 0;
    if (HMAC(EVP_sha256(), salt.data(), static_cast<int>(salt.size()),
             reinterpret_cast<const unsigned char*>(token.data()), token.size(), digest,
             &length) == nullptr)
    {
        return {};
    }
    static constexpr char hex[] = "0123456789abcdef";
    std::string           key(username);
    key += '\0';
    for (unsigned int index = 0; index < length; ++index)
    {
        key += hex[digest[index] >> 4];
        key += hex[digest[index] & 15];
    }
    return key;
}
};

// ---------------------------------------------------------------------------------------------
// Claims.
// ---------------------------------------------------------------------------------------------

using Claims = sptk::xdoc::SNode;

class XmqClaims final
{
public:
static sptk::xdoc::SNode find(const sptk::xdoc::SNode& root, const std::string_view path)
{
    if (!root || root->type() != sptk::xdoc::Node::Type::Object)
        return {};
    std::vector<sptk::String> names;
    size_t start = 0;
    while (start <= path.size())
    {
        const auto end = path.find('.', start);
        const auto part = path.substr(start, end == std::string_view::npos ? path.size() - start
                                                                           : end - start);
        if (part.empty())
            return {};
        names.emplace_back(part.data(), part.size());
        if (end == std::string_view::npos)
            break;
        start = end + 1;
    }
    const auto nodes = root->select(sptk::xdoc::Node::childXPath(names));
    return nodes.empty() ? sptk::xdoc::SNode{} : nodes.front();
}

static std::string string(const Claims& claims, const std::string_view path)
{
    const auto node = find(claims, path);
    const auto value = node ? node->textValue() : std::nullopt;
    return value ? std::string(*value) : std::string{};
}

static bool number(const Claims& claims, const std::string_view path, int64_t& result)
{
    const auto node = find(claims, path);
    const auto value = node ? node->integerValue() : std::nullopt;
    if (!value)
        return false;
    result = *value;
    return true;
}

static std::vector<std::string> strings(const Claims& claims, const std::string_view path)
{
    const auto node = find(claims, path);
    if (!node)
        return {};
    std::vector<std::string> values;
    for (const auto& value : node->textValues())
        values.emplace_back(value);
    return values;
}

static bool audienceMatches(const Claims& claims, const std::string& expected)
{
    const auto values = strings(claims, "aud");
    return std::find(values.begin(), values.end(), expected) != values.end();
}
};

/// Composition prevents callers from decoding a new token and accidentally treating unverified
/// grants as an authenticated identity. Only the protected header is exposed before verification.
class XmqJwt final
{
public:
    void parse(const std::string& token)
    {
        m_verified = false;
        m_token = token;
        m_jwt = sptk::JWT{};
        m_jwt.decode(m_token.c_str(), "", &m_header);
    }

    std::string algorithm() const { return XmqClaims::string(m_header.root(), "alg"); }
    std::string keyId() const { return XmqClaims::string(m_header.root(), "kid"); }

    void verify(const std::string& key, const std::string& algorithm)
    {
        m_verified = false;
        if (key.empty())
            throw std::runtime_error("JWT verification requires a key");
        const auto expected = sptk::JWT::str_alg(algorithm.c_str());
        if (expected == sptk::JWT::Algorithm::INVAL || expected == sptk::JWT::Algorithm::NONE ||
            this->algorithm() != algorithm)
            throw std::runtime_error("JWT algorithm does not match policy");
        m_jwt.decode(m_token.c_str(), sptk::String(key), expected);
        m_verified = true;
    }

    bool accepts(const Config& config) const
    {
        if (!m_verified) return false;
        const auto claims = m_jwt.grants.root();
        const auto now = static_cast<int64_t>(std::time(nullptr));
        const auto skew = static_cast<int64_t>(config.skewSeconds);
        int64_t expiry = 0, notBefore = 0;
        return XmqClaims::number(claims, "exp", expiry) && expiry > now - skew &&
               (!XmqClaims::number(claims, "nbf", notBefore) || notBefore <= now + skew) &&
               XmqClaims::string(claims, "iss") == config.issuer &&
               (config.audience.empty() || XmqClaims::audienceMatches(claims, config.audience));
    }

    int64_t expiry() const
    {
        int64_t value = 0;
        XmqClaims::number(m_jwt.grants.root(), "exp", value);
        return value;
    }

    std::string identity(const Config& config) const
    {
        return m_verified ? XmqClaims::string(m_jwt.grants.root(), config.usernameClaim) : std::string{};
    }

    std::vector<std::string> groups(const Config& config) const
    {
        return m_verified ? XmqClaims::strings(m_jwt.grants.root(), config.groupsClaim)
                          : std::vector<std::string>{};
    }

private:
    sptk::JWT m_jwt;
    sptk::xdoc::Document m_header;
    std::string m_token;
    bool m_verified {false};
};
} // namespace

// ---------------------------------------------------------------------------------------------
// The extension.
// ---------------------------------------------------------------------------------------------

namespace {

class JwtAuthenticator final : public xmq::XmqExtensionBase
{
public:
    using XmqExtensionBase::XmqExtensionBase;
    static constexpr bool NativeGroups = true;

    bool start() override
    {
        if (RAND_bytes(m_salt.data(), static_cast<int>(m_salt.size())) != 1)
        {
            m_salt.fill(0);
            return false;
        }
        return reload();
    }

    bool reload() override
    {
        try
        {
            auto config = std::make_shared<Config>();
            config->algorithm = setting("algorithm", "RS256");
            config->secret = setting("secret");
            config->publicKeyPem = setting("public_key");
            config->jwksUrl = setting("jwks_url");
            config->jwksCaFile = setting("jwks_ca_file");
            config->issuer = setting("issuer");
            config->audience = setting("audience");
            config->usernameClaim = setting("username_claim", "preferred_username");
            config->groupsClaim = setting("groups_claim", "groups");
            config->prefix = setting("username_prefix", "jwt/");
            config->mappings = parseMappings(setting("group_mappings"));
            config->skewSeconds = std::clamp(number("clock_skew_seconds", "30"), 0, 300);
            config->timeoutSeconds = std::clamp(number("timeout_seconds", "5"), 1, 60);
            config->cacheSeconds = std::clamp(number("cache_ttl_seconds", "60"), 0, 3600);
            config->negativeCacheSeconds =
                std::clamp(number("negative_cache_ttl_seconds", "10"), 0, 3600);
            config->cacheEntries = static_cast<size_t>(
                std::clamp(number("cache_max_entries", "4096"), 1, 1000000));
            config->recheckSeconds = number("recheck_seconds", "0");
            config->introspectionUrl = setting("introspection_url");
            config->introspectionCaFile = setting("introspection_ca_file");
            config->introspectionClientId = setting("introspection_client_id");
            config->introspectionClientSecret = setting("introspection_client_secret");
            config->denyListFile = setting("deny_list_file");
            validate(*config);
            if (!config->jwksUrl.empty() && !plainHttpAllowed(config->jwksUrl))
                throw std::runtime_error("JWT jwks_url must use https outside loopback");
            if (!config->introspectionUrl.empty() && !plainHttpAllowed(config->introspectionUrl))
                throw std::runtime_error("JWT introspection_url must use https outside loopback");
            auto jwks = std::make_shared<XmqJwksProvider>();
            jwks->configure(keySetLifetimeSeconds);
            if (!config->jwksUrl.empty() && config->publicKeyPem.empty())
            {
                // One fetch at load time, so a wrong URL or CA is reported where it is configured
                // rather than on the first connection.
                std::string error;
                if (!jwks->key(*config, config->algorithm, "", error))
                    throw std::runtime_error("JWT key set is not available: " + error);
            }
            auto cache = std::make_shared<XmqDecisionCache>();
            cache->configure(config->cacheSeconds, config->negativeCacheSeconds, config->cacheEntries);
            const std::scoped_lock lock(m_mutex);
            m_config = std::move(config);
            m_cache = std::move(cache);
            m_jwks = std::move(jwks);
            return true;
        }
        catch (const std::exception& error)
        {
            log(XMQ_LOG_ERROR, error.what());
            return false;
        }
    }

    xmq_auth_decision authenticate(const xmq_auth_request& request) override
    {
        std::vector<std::string> ignored;
        return authenticateInternal(request, ignored, true);
    }

    xmq_auth_decision authenticateWithGroups(const xmq_auth_request& request,
                                             std::vector<std::string>& groups) override
    {
        return authenticateInternal(request, groups, true);
    }

    xmq_auth_decision recheck(const xmq_auth_request& request) override
    {
        // A re-verification must never consult the decision cache: the cache exists so a repeated
        // CONNECT is cheap, and it would hide exactly what a recheck exists to notice - a token
        // that was once allowed going stale inside the cached lifetime.
        std::vector<std::string> ignored;
        return authenticateInternal(request, ignored, false);
    }

private:
    xmq_auth_decision authenticateInternal(const xmq_auth_request&   request,
                                           std::vector<std::string>& groups,
                                           bool                       useCache)
    {
        groups.clear();
        std::shared_ptr<const Config> config;
        std::shared_ptr<XmqDecisionCache> cache;
        std::shared_ptr<XmqJwksProvider> jwks;
        {
            const std::scoped_lock lock(m_mutex);
            config = m_config;
            cache = m_cache;
            jwks = m_jwks;
        }
        if (!config)
        {
            return XMQ_AUTH_SUBSYSTEM_ERROR;
        }
        if (request.password.data == nullptr || request.password.length == 0)
        {
            return XMQ_AUTH_NOT_HANDLED;
        }
        const std::string tokenText(request.password.data, request.password.length);
        if (!hasJwtShape(tokenText))
        {
            return XMQ_AUTH_NOT_HANDLED;
        }
        const std::string_view presentedName(request.username.data ? request.username.data : "",
                                             request.username.length);
        const auto key = XmqCredentialKey::make(m_salt, presentedName, tokenText);
        // A configured deny list or introspection endpoint must be consulted on every admission,
        // so the decision cache is bypassed and not written while either is enabled.
        const bool dynamicRevocation = !config->denyListFile.empty() || !config->introspectionUrl.empty();
        const bool caching = useCache && !dynamicRevocation;
        if (caching && !key.empty())
        {
            xmq_auth_decision        cached{};
            std::vector<std::string> cachedGroups;
            if (cache->find(key, cached, cachedGroups))
            {
                groups = std::move(cachedGroups);
                return cached;
            }
        }

        XmqJwt decodedToken;
        try
        {
            // Obtain the protected header's kid before choosing a JWKS key. Signature verification
            // happens in a second decode after that key has been selected.
            decodedToken.parse(tokenText);
        }
        catch (const std::exception&)
        {
            if (caching && !key.empty()) cache->store(key, XMQ_AUTH_DENY, {});
            return XMQ_AUTH_DENY;
        }
        const auto algorithm = decodedToken.algorithm();
        // Exactly the configured algorithm: accepting whatever the token asks for is how an
        // attacker turns RS256 into HS256 and signs with the public key as the secret.
        if (algorithm != config->algorithm)
        {
            log(XMQ_LOG_WARNING, "rejected a token that asks for " + algorithm + ", not " +
                                 config->algorithm);
            if (caching && !key.empty()) cache->store(key, XMQ_AUTH_DENY, {});
            return XMQ_AUTH_DENY;
        }

        std::string error;
        PkeyPtr     signingKey;
        std::string verificationKey;
        if (config->algorithm == "HS256")
        {
            verificationKey = config->secret;
        }
        else
        {
            const auto keyId = decodedToken.keyId();
            signingKey = jwks->key(*config, config->algorithm, keyId, error);
            if (!signingKey)
            {
                // A missing/unavailable JWKS is a subsystem failure, not a bad password.
                log(XMQ_LOG_ERROR, "JWT key set: " + error);
                return XMQ_AUTH_SUBSYSTEM_ERROR;
            }
            try
            {
                verificationKey = XmqJwkCodec::publicKeyPem(signingKey.get());
            }
            catch (const std::exception& exception)
            {
                log(XMQ_LOG_ERROR, exception.what());
                return XMQ_AUTH_SUBSYSTEM_ERROR;
            }
        }
        try
        {
            decodedToken.verify(verificationKey, config->algorithm);
        }
        catch (const std::exception&)
        {
            if (caching && !key.empty()) cache->store(key, XMQ_AUTH_DENY, {});
            return XMQ_AUTH_DENY;
        }

        if (!decodedToken.accepts(*config))
        {
            if (caching && !key.empty()) cache->store(key, XMQ_AUTH_DENY, {});
            return XMQ_AUTH_DENY;
        }

        const auto identity = decodedToken.identity(*config);
        if (identity.empty())
        {
            log(XMQ_LOG_WARNING, "rejected a token with no " + config->usernameClaim + " claim");
            if (caching && !key.empty()) cache->store(key, XMQ_AUTH_DENY, {});
            return XMQ_AUTH_DENY;
        }

        // The ABI lets an authenticator hand over groups, not a name: the session keeps the
        // username the client sent. So the token has to agree with it, or a token issued for one
        // identity could connect as another.
        if (presentedName != config->prefix + identity)
        {
            log(XMQ_LOG_WARNING, "rejected a token for " + identity + " presented as " +
                                 std::string(presentedName));
            if (caching && !key.empty()) cache->store(key, XMQ_AUTH_DENY, {});
            return XMQ_AUTH_DENY;
        }

        {
            std::string revocationError;
            bool        denied = false;
            if (!tokenDenied(*config, tokenText, denied, revocationError))
            {
                log(XMQ_LOG_ERROR, "JWT deny list: " + revocationError);
                return XMQ_AUTH_SUBSYSTEM_ERROR;
            }
            if (denied)
            {
                log(XMQ_LOG_WARNING, "rejected a token for " + identity + " that is on the deny list");
                return XMQ_AUTH_DENY;
            }
            bool active = false;
            if (!introspectToken(*config, tokenText, active, revocationError))
            {
                log(XMQ_LOG_ERROR, "JWT introspection: " + revocationError);
                return XMQ_AUTH_SUBSYSTEM_ERROR;
            }
            if (!config->introspectionUrl.empty() && !active)
            {
                log(XMQ_LOG_WARNING, "rejected a token for " + identity + " that the introspection endpoint reports inactive");
                return XMQ_AUTH_DENY;
            }
        }

        const auto claimedGroups = decodedToken.groups(*config);
        if (config->mappings.empty())
        {
            groups = claimedGroups;
        }
        else
        {
            for (const auto& mapping: config->mappings)
            {
                if (std::find(claimedGroups.begin(), claimedGroups.end(), mapping.claimValue) ==
                    claimedGroups.end())
                {
                    continue;
                }
                if (std::find(groups.begin(), groups.end(), mapping.group) == groups.end())
                {
                    groups.push_back(mapping.group);
                }
            }
            if (groups.empty())
            {
                log(XMQ_LOG_WARNING,
                    "token for " + identity + " names no group that is mapped, so it gets no access");
            }
        }
        if (caching && !key.empty()) cache->store(key, XMQ_AUTH_ALLOW, groups, decodedToken.expiry(), config->skewSeconds);
        return XMQ_AUTH_ALLOW;
    }

private:
    int number(const char* name, const char* fallback) const
    {
        const auto text = setting(name, fallback);
        int        value = 0;
        const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
        if (parsed.ec != std::errc() || parsed.ptr != text.data() + text.size())
            throw std::runtime_error(std::string("JWT ") + name + " must be an integer");
        return value;
    }

    mutable std::mutex            m_mutex;
    std::shared_ptr<const Config> m_config;
    std::shared_ptr<XmqDecisionCache> m_cache;
    std::shared_ptr<XmqJwksProvider>  m_jwks;
    std::array<unsigned char, 32> m_salt{};
};
} // namespace

const xmq_setting jwtSettings[]{
    {.name = "algorithm", .label = "Signature algorithm", .description = "HS256 verifies a shared secret; RS256 an RSA public key; ES256 a P-256 public key. Only the configured algorithm is accepted, so a token cannot choose its own", .type = XMQ_SETTING_CHOICE, .default_value = "RS256", .choices = "RS256,ES256,HS256", .required = 0},
    {.name = "secret", .label = "Shared secret", .description = "The HMAC secret for HS256, as the identity provider has it. Not used by RS256 or ES256", .type = XMQ_SETTING_SECRET, .default_value = nullptr, .choices = nullptr, .required = 0},
    {.name = "public_key", .label = "Public key (PEM)", .description = "PEM public key for RS256 or ES256. Leave empty to take the keys from jwks_url instead", .type = XMQ_SETTING_STRING, .default_value = nullptr, .choices = nullptr, .required = 0},
    {.name = "jwks_url", .label = "JWKS URL", .description = "The issuer's JSON Web Key Set, fetched over verified TLS and refreshed when a token names a key it does not hold", .type = XMQ_SETTING_STRING, .default_value = nullptr, .choices = nullptr, .required = 0},
    {.name = "jwks_ca_file", .label = "JWKS CA certificate", .description = "The CA that signed the JWKS server's certificate - not the token signing key. Empty uses the system trust store", .type = XMQ_SETTING_STRING, .default_value = nullptr, .choices = nullptr, .required = 0},
    {.name = "issuer", .label = "Issuer", .description = "The exact iss claim every accepted token must carry, for example https://keycloak.example.org/realms/xmq", .type = XMQ_SETTING_STRING, .default_value = nullptr, .choices = nullptr, .required = 1},
    {.name = "audience", .label = "Audience", .description = "The aud claim a token must name. Empty accepts any audience, which is weaker: leave it set wherever the provider issues one", .type = XMQ_SETTING_STRING, .default_value = nullptr, .choices = nullptr, .required = 0},
    {.name = "username_claim", .label = "Username claim", .description = "Claim that carries the identity; a dotted path is allowed, for example preferred_username", .type = XMQ_SETTING_STRING, .default_value = "preferred_username", .choices = nullptr, .required = 0},
    {.name = "groups_claim", .label = "Groups claim", .description = "Claim that carries group or role names, as a string or an array; a dotted path is allowed, for example realm_access.roles", .type = XMQ_SETTING_STRING, .default_value = "groups", .choices = nullptr, .required = 0},
    {.name = "username_prefix", .label = "Username prefix", .description = "Prefix the identity from the token is presented with, so a token cannot stand in for a local account of the same name. The client sends this as its MQTT username and the token as its password; empty requires the claim to be sent as it is", .type = XMQ_SETTING_STRING, .default_value = "jwt/", .choices = nullptr, .required = 0},
    {.name = "group_mappings", .label = "Claims to XMQ groups", .description = "One 'claim value => existing XMQ group' per line. Empty passes the claim values through as group names", .type = XMQ_SETTING_STRING, .default_value = nullptr, .choices = nullptr, .required = 0},
    {.name = "clock_skew_seconds", .label = "Clock skew (seconds)", .description = "How far a token's exp and nbf may disagree with this host's clock", .type = XMQ_SETTING_INTEGER, .default_value = "30", .choices = nullptr, .required = 0},
    {.name = "timeout_seconds", .label = "Operation timeout (seconds)", .description = "Timeout for fetching the key set", .type = XMQ_SETTING_INTEGER, .default_value = "5", .choices = nullptr, .required = 0},
    {.name = "cache_ttl_seconds", .label = "Cache verified tokens (seconds)", .description = "How long a verified token and its groups are remembered. 0 disables the cache", .type = XMQ_SETTING_INTEGER, .default_value = "60", .choices = nullptr, .required = 0},
    {.name = "negative_cache_ttl_seconds", .label = "Cache refused tokens (seconds)", .description = "How long a refused token is remembered; 0 disables it", .type = XMQ_SETTING_INTEGER, .default_value = "10", .choices = nullptr, .required = 0},
    {.name = "cache_max_entries", .label = "Cached tokens", .description = "Upper bound on remembered tokens, least recently used evicted first", .type = XMQ_SETTING_INTEGER, .default_value = "4096", .choices = nullptr, .required = 0},
    {.name = "recheck_seconds", .label = "Re-check interval", .description = "How often connected clients are re-verified against the current key set (0 switches it off). Each interval costs one re-verification per client", .type = XMQ_SETTING_INTEGER, .default_value = "0", .choices = nullptr, .required = 0},
    {.name = "introspection_url", .label = "Introspection URL", .description = "Optional RFC 7662 token introspection endpoint. When set, every CONNECT and periodic re-check asks it whether the token is still active; an inactive or unreachable endpoint refuses the client", .type = XMQ_SETTING_STRING, .default_value = nullptr, .choices = nullptr, .required = 0},
    {.name = "introspection_ca_file", .label = "Introspection CA certificate", .description = "The CA that signed the introspection endpoint's certificate. Empty uses jwks_ca_file, then the system store", .type = XMQ_SETTING_STRING, .default_value = nullptr, .choices = nullptr, .required = 0},
    {.name = "introspection_client_id", .label = "Introspection client id", .description = "Optional HTTP Basic user name for the introspection endpoint", .type = XMQ_SETTING_STRING, .default_value = nullptr, .choices = nullptr, .required = 0},
    {.name = "introspection_client_secret", .label = "Introspection client secret", .description = "Optional HTTP Basic password for the introspection endpoint. Secret; never shown again", .type = XMQ_SETTING_SECRET, .default_value = nullptr, .choices = nullptr, .required = 0},
    {.name = "deny_list_file", .label = "Deny list file", .description = "Optional file of revoked tokens, one token per line; read on every CONNECT and re-check so a line appended revokes the token without a reload", .type = XMQ_SETTING_STRING, .default_value = nullptr, .choices = nullptr, .required = 0}
};

XMQ_DEFINE_EXTENSION_DESCRIBED(JwtAuthenticator, "jwt", "0.1", XMQ_CAP_AUTHENTICATOR | XMQ_CAP_PERIODIC_RECHECK,
                               "JSON Web Token authentication (HS256, RS256, ES256) with claims mapped to XMQ groups",
                               jwtSettings, "authentication")
