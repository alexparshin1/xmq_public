/* Copyright (c) 2026 Alexey Parshin. MPL-2.0. */
// Standalone harness: drives the same class and host ABI as the shared library, without a broker.
#include "../Jwt.cpp"

#include <openssl/core_names.h>
#include <openssl/ec.h>
#include <openssl/evp.h>
#include <openssl/rsa.h>

#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>

#ifndef _WIN32
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#endif

namespace {

constexpr char base64Alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

std::map<std::string, std::string> settings;

void logMessage(void*, xmq_log_priority, const char* message)
{
    std::cerr << message << '\n';
}

int64_t getSetting(void*, const char* key, char* buffer, size_t capacity)
{
    const auto found = settings.find(key);
    if (found == settings.end())
    {
        return -1;
    }
    const auto size = found->second.size() + 1;
    if (buffer && capacity >= size)
    {
        std::memcpy(buffer, found->second.c_str(), size);
    }
    return static_cast<int64_t>(size - 1);
}

void expect(const bool condition, const char* message)
{
    if (!condition)
    {
        throw std::runtime_error(message);
    }
}

std::string base64UrlEncode(const std::string_view bytes)
{
    std::string encoded;
    size_t      position = 0;
    while (position < bytes.size())
    {
        const auto remaining = bytes.size() - position;
        uint32_t   buffer = static_cast<unsigned char>(bytes[position]) << 16;
        if (remaining > 1) buffer |= static_cast<unsigned char>(bytes[position + 1]) << 8;
        if (remaining > 2) buffer |= static_cast<unsigned char>(bytes[position + 2]);
        encoded.push_back(base64Alphabet[(buffer >> 18) & 63]);
        encoded.push_back(base64Alphabet[(buffer >> 12) & 63]);
        if (remaining > 1) encoded.push_back(base64Alphabet[(buffer >> 6) & 63]);
        if (remaining > 2) encoded.push_back(base64Alphabet[buffer & 63]);
        position += 3;
    }
    return encoded;
}

std::string field(const std::string& name, const std::string& value)
{
    return "\"" + name + "\":\"" + value + "\"";
}

struct Signer
{
    std::string        algorithm;
    std::string        secret;   ///< HS256
    EVP_PKEY*          key {};   ///< RS256/ES256
};

std::string sign(const Signer& signer, const std::string& signingInput)
{
    if (signer.algorithm == "HS256")
    {
        unsigned char digest[EVP_MAX_MD_SIZE];
        unsigned int  length = 0;
        HMAC(EVP_sha256(), signer.secret.data(), static_cast<int>(signer.secret.size()),
             reinterpret_cast<const unsigned char*>(signingInput.data()), signingInput.size(),
             digest, &length);
        return std::string(reinterpret_cast<char*>(digest), length);
    }
    const std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context(EVP_MD_CTX_new(),
                                                                          EVP_MD_CTX_free);
    EVP_DigestSignInit(context.get(), nullptr, EVP_sha256(), nullptr, signer.key);
    size_t signatureSize = 0;
    EVP_DigestSign(context.get(), nullptr, &signatureSize,
                   reinterpret_cast<const unsigned char*>(signingInput.data()),
                   signingInput.size());
    std::string signature(signatureSize, '\0');
    EVP_DigestSign(context.get(), reinterpret_cast<unsigned char*>(signature.data()),
                   &signatureSize,
                   reinterpret_cast<const unsigned char*>(signingInput.data()),
                   signingInput.size());
    signature.resize(signatureSize);
    if (signer.algorithm != "ES256")
    {
        return signature;
    }
    // OpenSSL signs with DER; a JWT carries r||s.
    const unsigned char* derPosition = reinterpret_cast<const unsigned char*>(signature.data());
    ECDSA_SIG*           ecdsa = d2i_ECDSA_SIG(nullptr, &derPosition,
                                               static_cast<long>(signature.size()));
    if (ecdsa == nullptr)
    {
        throw std::runtime_error("ES256 signature could not be decoded");
    }
    const BIGNUM* r = nullptr;
    const BIGNUM* s = nullptr;
    ECDSA_SIG_get0(ecdsa, &r, &s);
    std::string raw(64, '\0');
    BN_bn2binpad(r, reinterpret_cast<unsigned char*>(raw.data()), 32);
    BN_bn2binpad(s, reinterpret_cast<unsigned char*>(raw.data() + 32), 32);
    ECDSA_SIG_free(ecdsa);
    return raw;
}

std::string makeToken(const std::string& header, const std::string& claims, const Signer& signer)
{
    const auto signingInput = base64UrlEncode(header) + "." + base64UrlEncode(claims);
    return signingInput + "." + base64UrlEncode(sign(signer, signingInput));
}

std::string claimsWith(const std::string& extra)
{
    const auto now = std::time(nullptr);
    return "{\"iss\":\"https://idp.example.org/realms/xmq\",\"aud\":\"xmq\","
           "\"preferred_username\":\"alice\",\"groups\":[\"Operators\"],"
           "\"exp\":" + std::to_string(now + 300) + ",\"nbf\":" + std::to_string(now - 10) +
           (extra.empty() ? "" : "," + extra) + "}";
}

/// A JWKS document holding one RSA public key, as a provider would publish it.
std::string jwksFor(EVP_PKEY* key, const std::string& keyId)
{
    BIGNUM* n = nullptr;
    BIGNUM* e = nullptr;
    EVP_PKEY_get_bn_param(key, OSSL_PKEY_PARAM_RSA_N, &n);
    EVP_PKEY_get_bn_param(key, OSSL_PKEY_PARAM_RSA_E, &e);
    std::string modulus(BN_num_bytes(n), '\0');
    std::string exponent(BN_num_bytes(e), '\0');
    BN_bn2bin(n, reinterpret_cast<unsigned char*>(modulus.data()));
    BN_bn2bin(e, reinterpret_cast<unsigned char*>(exponent.data()));
    BN_free(n);
    BN_free(e);
    return "{\"keys\":[{\"kty\":\"RSA\",\"kid\":\"" + keyId +
           "\",\"use\":\"sig\",\"alg\":\"RS256\",\"n\":\"" +
           base64UrlEncode(modulus) + "\",\"e\":\"" + base64UrlEncode(exponent) + "\"}]}";
}

EVP_PKEY* generateRsa()
{
    EVP_PKEY_CTX* context = EVP_PKEY_CTX_new_from_name(nullptr, "RSA", nullptr);
    EVP_PKEY_keygen_init(context);
    EVP_PKEY_CTX_set_rsa_keygen_bits(context, 2048);
    EVP_PKEY* key = nullptr;
    EVP_PKEY_keygen(context, &key);
    EVP_PKEY_CTX_free(context);
    return key;
}

EVP_PKEY* generateEc()
{
    EVP_PKEY_CTX* context = EVP_PKEY_CTX_new_from_name(nullptr, "EC", nullptr);
    EVP_PKEY_keygen_init(context);
    EVP_PKEY_CTX_set_group_name(context, "prime256v1");
    EVP_PKEY* key = nullptr;
    EVP_PKEY_keygen(context, &key);
    EVP_PKEY_CTX_free(context);
    return key;
}

std::string publicPem(EVP_PKEY* key)
{
    BIO* raw = BIO_new(BIO_s_mem());
    PEM_write_bio_PUBKEY(raw, key);
    char*      data = nullptr;
    const auto length = BIO_get_mem_data(raw, &data);
    const std::string pem(data, static_cast<size_t>(length));
    BIO_free(raw);
    return pem;
}

xmq_auth_decision auth(const std::string& username, const std::string& password)
{
    xmq_host host {};
    host.struct_size = sizeof(host);
    host.setting = getSetting;
    host.log = logMessage;
    JwtAuthenticator extension(host);
    if (!extension.start())
    {
        throw std::runtime_error("the settings were not accepted");
    }
    xmq_auth_request request {};
    request.username = {username.data(), username.size()};
    request.password = {password.data(), password.size()};
    return extension.authenticate(request);
}

xmq_auth_decision auth(JwtAuthenticator& extension, const std::string& username,
                       const std::string& password)
{
    xmq_auth_request request {};
    request.username = {username.data(), username.size()};
    request.password = {password.data(), password.size()};
    return extension.authenticate(request);
}

xmq_auth_decision authWithGroups(JwtAuthenticator& extension, const std::string& username,
                                 const std::string& password, std::vector<std::string>& groups)
{
    xmq_auth_request request {};
    request.username = {username.data(), username.size()};
    request.password = {password.data(), password.size()};
    return extension.authenticateWithGroups(request, groups);
}

xmq_auth_decision recheck(JwtAuthenticator& extension, const std::string& username,
                         const std::string& password)
{
    xmq_auth_request request {};
    request.username = {username.data(), username.size()};
    request.password = {password.data(), password.size()};
    return extension.recheck(request);
}

int64_t epoch(const int offset)
{
    return static_cast<int64_t>(std::time(nullptr)) + offset;
}

} // namespace

int main()
{
    try
    {
        {
            const auto mappings = parseMappings(
                "\n Operators \t=> MQTT Operators \r\ninvalid\n=>missing\nmissing=> \n"
                "Readers=>MQTT Readers\n");
            expect(mappings.size() == 2, "group mappings ignore incomplete lines");
            expect(mappings[0].claimValue == "Operators" && mappings[0].group == "MQTT Operators",
                   "SPTK trims group mapping whitespace and CRLF");
            expect(mappings[1].claimValue == "Readers" && mappings[1].group == "MQTT Readers",
                   "SPTK splits group mapping lines");
        }

        // SPTK owns URL parsing; XMQ only applies the loopback HTTP policy.
        {
            expect(plainHttpAllowed("http://127.0.0.1:8080/jwks"), "loopback HTTP is allowed");
            expect(plainHttpAllowed("http://[::1]/jwks"), "IPv6 loopback parses correctly");
            expect(!plainHttpAllowed("http://issuer.example/jwks"), "remote HTTP is refused");
            expect(!plainHttpAllowed("http://localhost:65536/jwks"), "oversized port is refused");
            expect(!plainHttpAllowed("http://localhost:80x/jwks"), "non-numeric port is refused");
            std::string error;
            expect(!httpsGet("https://localhost:65536/jwks", "", 1, error),
                   "invalid URL is refused before networking");
        }

        // base64url: the URL-safe alphabet, no padding, and a padding-bit check that refuses a
        // re-encoded value a signer never produced.
        {
            expect(XmqJwkCodec::base64UrlDecode("SGVsbG8") == std::string("Hello"), "base64url without padding");
            expect(XmqJwkCodec::base64UrlDecode("aGVsbG8td29ybGQ") == std::string("hello-world"),
                   "base64url alphabet");
            expect(!XmqJwkCodec::base64UrlDecode("a+b/").has_value(), "base64url refuses the padded alphabet");
            expect(XmqJwkCodec::base64UrlDecode("AA") == std::string(1, '\0'), "zero bytes survive");
        }

        // A password without JWT's three-part shape remains available to the rest of the chain.
        {
            expect(!hasJwtShape("hunter2"), "a password is not a token");
            expect(!hasJwtShape("a.b"), "two parts are not a token");
            expect(!hasJwtShape("a.b.c.d"), "four parts are not a token");
            expect(hasJwtShape("a.b.c"), "three parts are routed to SPTK::JWT");
        }

        // The XMQ policy wrapper never exposes an unverified identity, including after reuse.
        {
            Config config;
            config.algorithm = "HS256";
            config.issuer = "https://idp.example.org/realms/xmq";
            config.audience = "xmq";
            const Signer signer {.algorithm = "HS256", .secret = "test-secret"};
            const auto token = makeToken(R"({"alg":"HS256","kid":"test-key"})", claimsWith(""), signer);
            XmqJwt jwt;
            jwt.parse(token);
            expect(jwt.keyId() == "test-key", "header is available for key selection");
            expect(!jwt.accepts(config) && jwt.identity(config).empty() && jwt.groups(config).empty(),
                   "parsed claims are not an authenticated identity");
            jwt.verify("test-secret", "HS256");
            expect(jwt.accepts(config) && jwt.identity(config) == "alice",
                   "verified claims can be evaluated by the XMQ policy");
            jwt.parse(token);
            expect(!jwt.accepts(config) && jwt.identity(config).empty(),
                   "parsing another token resets verification");
            bool refused = false;
            try { jwt.verify("wrong-secret", "HS256"); }
            catch (const std::exception&) { refused = true; }
            expect(refused && jwt.identity(config).empty(), "failed verification exposes no identity");
        }

        // HS256 through the extension itself: the identity must match the token, and a tampered
        // token, another secret, an expired token or another issuer are all refused.
        {
            settings = {{"algorithm", "HS256"}, {"secret", "test-secret"},
                        {"issuer", "https://idp.example.org/realms/xmq"},
                        {"audience", "xmq"}, {"groups_claim", "groups"}};
            const Signer signer {.algorithm = "HS256", .secret = "test-secret"};
            const auto   header = R"({"alg":"HS256","typ":"JWT"})";
            const auto   token = makeToken(header, claimsWith(""), signer);
            expect(auth("jwt/alice", token) == XMQ_AUTH_ALLOW, "a good HS256 token is admitted");

            xmq_host host {};
            host.struct_size = sizeof(host);
            host.setting = getSetting;
            host.log = logMessage;
            JwtAuthenticator extension(host);
            expect(extension.start(), "HS256 settings accepted");
            expect(auth(extension, "jwt/alice", token) == XMQ_AUTH_ALLOW, "and admitted again");
            expect(auth(extension, "jwt/bob", token) == XMQ_AUTH_DENY,
                   "a token for alice presented as bob is refused");

            auto tampered = token;
            tampered.back() = tampered.back() == 'A' ? 'B' : 'A';
            expect(auth(extension, "jwt/alice", tampered) == XMQ_AUTH_DENY,
                   "a tampered signature is refused");

            const Signer other {.algorithm = "HS256", .secret = "another-secret"};
            const auto   foreign = makeToken(header, claimsWith(""), other);
            expect(auth(extension, "jwt/alice", foreign) == XMQ_AUTH_DENY,
                   "a token signed with another secret is refused");

            const auto  expired = makeToken(header, claimsWith(field("iss", "https://idp.example.org/realms/xmq")), signer);
            expect(auth(extension, "jwt/alice", expired) == XMQ_AUTH_ALLOW, "precondition: valid");

            const auto expiredToken = makeToken(
                header,
                "{\"iss\":\"https://idp.example.org/realms/xmq\",\"aud\":\"xmq\","
                "\"preferred_username\":\"alice\",\"exp\":" + std::to_string(epoch(-600)) + "}",
                signer);
            expect(auth(extension, "jwt/alice", expiredToken) == XMQ_AUTH_DENY,
                   "an expired token is refused");

            const auto noExpiry = makeToken(
                header,
                "{\"iss\":\"https://idp.example.org/realms/xmq\",\"aud\":\"xmq\","
                "\"preferred_username\":\"alice\"}",
                signer);
            expect(auth(extension, "jwt/alice", noExpiry) == XMQ_AUTH_DENY,
                   "a token without an expiry is refused");

            const auto futureToken = makeToken(
                header,
                "{\"iss\":\"https://idp.example.org/realms/xmq\",\"aud\":\"xmq\","
                "\"preferred_username\":\"alice\",\"exp\":" + std::to_string(epoch(300)) +
                    ",\"nbf\":" + std::to_string(epoch(3600)) + "}",
                signer);
            expect(auth(extension, "jwt/alice", futureToken) == XMQ_AUTH_DENY,
                   "a token that is not valid yet is refused");

            const auto wrongIssuer = makeToken(
                header,
                "{\"iss\":\"https://other.example.org\",\"aud\":\"xmq\","
                "\"preferred_username\":\"alice\",\"exp\":" + std::to_string(epoch(300)) + "}",
                signer);
            expect(auth(extension, "jwt/alice", wrongIssuer) == XMQ_AUTH_DENY,
                   "another issuer is refused");

            const auto wrongAudience = makeToken(
                header,
                "{\"iss\":\"https://idp.example.org/realms/xmq\",\"aud\":\"other\","
                "\"preferred_username\":\"alice\",\"exp\":" + std::to_string(epoch(300)) + "}",
                signer);
            expect(auth(extension, "jwt/alice", wrongAudience) == XMQ_AUTH_DENY,
                   "another audience is refused");

            // A token asking for an algorithm the extension does not use is refused before the
            // key matters: this is the RS256-to-HS256 substitution.
            const auto wrongAlgorithm = makeToken(R"({"alg":"HS512"})", claimsWith(""), signer);
            expect(auth(extension, "jwt/alice", wrongAlgorithm) == XMQ_AUTH_DENY,
                   "a token chooses neither the algorithm nor the key");
        }

        // SPTK's parsed xdoc claims preserve direct-vs-nested lookup, string arrays and audience
        // arrays while the extension keeps claim selection configurable.
        {
            settings = {{"algorithm", "HS256"}, {"secret", "test-secret"},
                        {"issuer", "https://idp.example.org/realms/xmq"},
                        {"audience", "xmq"},
                        {"username_claim", "identity.preferred"},
                        {"groups_claim", "realm_access.roles"}};
            const Signer signer {.algorithm = "HS256", .secret = "test-secret"};
            const std::string claims =
                "{\"iss\":\"https://idp.example.org/realms/xmq\","
                "\"aud\":[\"other\",\"xmq\"],"
                "\"identity\":{\"preferred\":\"alice\"},"
                "\"realm_access\":{\"roles\":[\"Operators\",\"Readers\",7]},"
                "\"exp\":" + std::to_string(epoch(300)) + "}";
            const auto token = makeToken(R"({"alg":"HS256","typ":"JWT"})", claims, signer);

            xmq_host host {};
            host.struct_size = sizeof(host);
            host.setting = getSetting;
            host.log = logMessage;
            JwtAuthenticator extension(host);
            expect(extension.start(), "nested claim settings accepted");
            std::vector<std::string> groups;
            expect(authWithGroups(extension, "jwt/alice", token, groups) == XMQ_AUTH_ALLOW,
                   "nested identity and audience array claims are accepted");
            expect(groups == std::vector<std::string>({"Operators", "Readers"}),
                   "string members of nested group arrays are returned");
            extension.stop();
        }

        // RS256 and ES256 with a configured public key.
        {
            const std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> rsa(generateRsa(), EVP_PKEY_free);
            const std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> ec(generateEc(), EVP_PKEY_free);
            for (const auto& [algorithm, key]:
                 std::vector<std::pair<std::string, EVP_PKEY*>> {{"RS256", rsa.get()},
                                                                 {"ES256", ec.get()}})
            {
                settings = {{"algorithm", algorithm}, {"public_key", publicPem(key)},
                            {"issuer", "https://idp.example.org/realms/xmq"},
                            {"audience", "xmq"}};
                const Signer signer {.algorithm = algorithm, .key = key};
                const auto   header = "{\"alg\":\"" + algorithm + "\",\"typ\":\"JWT\"}";
                const auto   token = makeToken(header, claimsWith(""), signer);
                expect(auth("jwt/alice", token) == XMQ_AUTH_ALLOW,
                       (algorithm + " token is admitted").c_str());

                // Signed by the other key of the same kind: the signature, not the header, decides.
                const std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> otherKey(
                    algorithm == "RS256" ? generateRsa() : generateEc(), EVP_PKEY_free);
                const Signer other {.algorithm = algorithm, .key = otherKey.get()};
                const auto   foreign = makeToken(header, claimsWith(""), other);
                expect(auth("jwt/alice", foreign) == XMQ_AUTH_DENY,
                       "a signature from another key is refused");
            }
        }

        // A JWKS document: keys are matched by kid and algorithm, and an unusable set is an error
        // rather than an empty answer.
        {
            const std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> rsa(generateRsa(), EVP_PKEY_free);
            sptk::xdoc::Document document;
            document.load(sptk::Buffer(jwksFor(rsa.get(), "k1")));
            const auto keys = XmqJwkCodec::keysFromJwks(document.root());
            expect(keys.size() == 1 && keys[0].keyId == "k1" && keys[0].key,
                   "an RSA JWK becomes a key");
            const Signer signer {.algorithm = "RS256", .key = rsa.get()};
            const auto   token = makeToken(R"({"alg":"RS256","kid":"k1"})", claimsWith(""), signer);
            sptk::JWT verifier;
            verifier.decode(token.c_str(), publicPem(keys[0].key.get()), sptk::JWT::Algorithm::RS256);
            expect(verifier.get_alg() == sptk::JWT::Algorithm::RS256,
                   "SPTK verifies a token against the JWK");
            sptk::xdoc::Document emptySet;
            emptySet.load(sptk::Buffer("{\"keys\":[]}"));
            expect(XmqJwkCodec::keysFromJwks(emptySet.root()).empty(), "an empty JWKS holds nothing");
        }

        // EC JWK import uses provider parameters too: the raw point must still be P-256 and on
        // the curve. Checking only the coordinate lengths would accept attacker-supplied garbage.
        {
            const std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> ec(generateEc(), EVP_PKEY_free);
            std::array<unsigned char, 65> point {};
            size_t length = 0;
            expect(EVP_PKEY_get_octet_string_param(ec.get(), OSSL_PKEY_PARAM_PUB_KEY,
                                                   point.data(), point.size(), &length) == 1 &&
                       length == point.size() && point[0] == 4,
                   "an EC provider exports an uncompressed P-256 point");
            const auto x = base64UrlEncode(std::string_view(reinterpret_cast<const char*>(point.data() + 1), 32));
            const auto y = base64UrlEncode(std::string_view(reinterpret_cast<const char*>(point.data() + 33), 32));
            const auto key = XmqJwkCodec::ecKeyFromJwk("P-256", x, y);
            expect(static_cast<bool>(key), "a P-256 JWK imports through the provider");
            const Signer signer {.algorithm = "ES256", .key = ec.get()};
            const auto token = makeToken(R"({"alg":"ES256"})", claimsWith(""), signer);
            sptk::JWT verifier;
            verifier.decode(token.c_str(), publicPem(key.get()), sptk::JWT::Algorithm::ES256);
            expect(verifier.get_alg() == sptk::JWT::Algorithm::ES256,
                   "SPTK verifies ES256 with the imported EC JWK");
            expect(!XmqJwkCodec::ecKeyFromJwk("P-384", x, y), "another curve is refused");
            expect(!XmqJwkCodec::ecKeyFromJwk("P-256", "AA", y), "a short coordinate is refused");
            const auto zero = base64UrlEncode(std::string(32, '\0'));
            expect(!XmqJwkCodec::ecKeyFromJwk("P-256", zero, zero), "a point outside the curve is refused");
            expect(!XmqJwkCodec::rsaKeyFromJwk("", "AQAB"), "an absent RSA modulus is refused");
            expect(!XmqJwkCodec::rsaKeyFromJwk("AA", "AA"), "invalid RSA parameters are refused");
        }

        // The decision cache: lifetimes both ways, an outage never stored, and reload clearing it.
        {
            XmqDecisionCache cache;
            xmq_auth_decision decision {};
            std::vector<std::string> groups;
            cache.configure(60, 10, 4096);
            cache.store("allow", XMQ_AUTH_ALLOW, {"Operators"});
            expect(cache.find("allow", decision, groups) && decision == XMQ_AUTH_ALLOW &&
                   groups.size() == 1, "an allow is remembered with its groups");
            const auto now = static_cast<int64_t>(std::time(nullptr));
            cache.store("expired-token", XMQ_AUTH_ALLOW, {}, now - 60, 30);
            expect(!cache.find("expired-token", decision, groups), "token expiry overrides cache TTL");
            cache.store("within-skew", XMQ_AUTH_ALLOW, {}, now - 1, 30);
            expect(cache.find("within-skew", decision, groups), "token clock skew still applies");
            cache.store("deny", XMQ_AUTH_DENY, {});
            expect(cache.find("deny", decision, groups) && decision == XMQ_AUTH_DENY,
                   "a refusal is remembered");
            cache.store("outage", XMQ_AUTH_SUBSYSTEM_ERROR, {});
            expect(!cache.find("outage", decision, groups), "an outage is never remembered");
            cache.configure(0, 10, 4096);
            cache.store("fresh", XMQ_AUTH_ALLOW, {});
            expect(!cache.find("fresh", decision, groups), "zero positive lifetime caches nothing");
            cache.configure(1, 1, 4096);
            cache.store("young", XMQ_AUTH_ALLOW, {});
            expect(cache.find("young", decision, groups), "precondition: young entry hits");
            std::this_thread::sleep_for(std::chrono::milliseconds(1200));
            expect(!cache.find("young", decision, groups), "an expired entry misses");
            cache.configure(60, 10, 2);
            cache.store("x", XMQ_AUTH_ALLOW, {});
            cache.store("y", XMQ_AUTH_ALLOW, {});
            expect(cache.find("x", decision, groups), "precondition: both present");
            cache.store("z", XMQ_AUTH_ALLOW, {});
            expect(cache.find("x", decision, groups) && !cache.find("y", decision, groups) &&
                   cache.find("z", decision, groups), "the least recently used entry goes first");
        }

        // A keyed cache key: never the token itself, and a restart shares no keys.
        {
            std::array<unsigned char, 32> salt {};
            salt.fill(9);
            const auto key = XmqCredentialKey::make(salt, "jwt/alice", "header.payload.signature");
            expect(!key.empty() &&
                       key == XmqCredentialKey::make(salt, "jwt/alice", "header.payload.signature"),
                   "the same token gives the same key");
            expect(key != XmqCredentialKey::make(salt, "jwt/alice", "header.payload.other"),
                   "another token, another key");
            expect(key != XmqCredentialKey::make(salt, "jwt/bob", "header.payload.signature"),
                   "another identity, another key");
            expect(key.find("payload") == std::string::npos, "the key does not carry the token");
            expect(XmqCredentialKey::make(std::array<unsigned char, 32> {}, "jwt/alice", "token").empty(),
                   "without entropy nothing is cached");
        }

        // Periodic re-verification: recheck() re-verifies the token against the current key set
        // and refuses a stale one, without consulting the decision cache.
        {
            settings = {{"algorithm", "HS256"}, {"secret", "test-secret"},
                        {"issuer", "https://idp.example.org/realms/xmq"},
                        {"audience", "xmq"}, {"groups_claim", "groups"},
                        {"recheck_seconds", "60"}};
            const Signer signer {.algorithm = "HS256", .secret = "test-secret"};
            const auto   header = R"({"alg":"HS256","typ":"JWT"})";
            const auto   token = makeToken(header, claimsWith(""), signer);
            xmq_host host {};
            host.struct_size = sizeof(host);
            host.setting = getSetting;
            host.log = logMessage;
            JwtAuthenticator extension(host);
            expect(extension.start(), "recheck settings accepted");
            expect(auth(extension, "jwt/alice", token) == XMQ_AUTH_ALLOW,
                   "precondition: authenticate admits the token");
            expect(recheck(extension, "jwt/alice", token) == XMQ_AUTH_ALLOW,
                   "recheck admits a valid token");

            const auto expired = makeToken(
                header,
                "{\"iss\":\"https://idp.example.org/realms/xmq\",\"aud\":\"xmq\","
                "\"preferred_username\":\"alice\",\"exp\":" + std::to_string(epoch(-600)) + "}",
                signer);
            expect(recheck(extension, "jwt/alice", expired) == XMQ_AUTH_DENY,
                   "recheck refuses an expired token");

            expect(recheck(extension, "jwt/alice", "hunter2") == XMQ_AUTH_NOT_HANDLED,
                   "recheck ignores a password that is not a token");

            xmq_auth_request emptyRequest {};
            expect(extension.recheck(emptyRequest) == XMQ_AUTH_NOT_HANDLED,
                   "recheck ignores a request with no password");
            extension.stop();
        }

        // recheck_seconds is validated, not silently clamped: --check-config refuses the same
        // range, and a broker told the setting is usable must not start with a different one.
        {
            const Signer signer {.algorithm = "HS256", .secret = "test-secret"};
            const auto   token = makeToken(R"({"alg":"HS256","typ":"JWT"})", claimsWith(""), signer);
            for (const char* value : {"-1", "86401", "not-a-number"})
            {
                settings = {{"algorithm", "HS256"}, {"secret", "test-secret"},
                            {"issuer", "https://idp.example.org/realms/xmq"},
                            {"audience", "xmq"}, {"recheck_seconds", value}};
                xmq_host host {};
                host.struct_size = sizeof(host);
                host.setting = getSetting;
                host.log = logMessage;
                JwtAuthenticator extension(host);
                expect(!extension.start(), "an out-of-range recheck_seconds is refused");
            }
            settings = {{"algorithm", "HS256"}, {"secret", "test-secret"},
                        {"issuer", "https://idp.example.org/realms/xmq"},
                        {"audience", "xmq"}, {"recheck_seconds", "86400"}};
            xmq_host host {};
            host.struct_size = sizeof(host);
            host.setting = getSetting;
            host.log = logMessage;
            JwtAuthenticator extension(host);
            expect(extension.start(), "the upper bound recheck_seconds is accepted");
            expect(auth(extension, "jwt/alice", token) == XMQ_AUTH_ALLOW, "valid token admitted");
            extension.stop();
        }

        // Deny list: revocation takes effect on the next check without a reload and bypasses the
        // decision cache; an unreadable deny-list file fails closed.
        {
            const auto path = std::filesystem::temp_directory_path() /
                              ("xmq_jwt_deny_list_" + std::to_string(std::time(nullptr)) + ".txt");
            { std::ofstream empty(path); }
            settings = {{"algorithm", "HS256"}, {"secret", "test-secret"},
                        {"issuer", "https://idp.example.org/realms/xmq"},
                        {"audience", "xmq"}, {"cache_ttl_seconds", "60"},
                        {"deny_list_file", path.string()}};
            const Signer signer {.algorithm = "HS256", .secret = "test-secret"};
            const auto   token = makeToken(R"({"alg":"HS256","typ":"JWT"})", claimsWith(""), signer);
            xmq_host host {};
            host.struct_size = sizeof(host);
            host.setting = getSetting;
            host.log = logMessage;
            JwtAuthenticator extension(host);
            expect(extension.start(), "deny list settings accepted");
            expect(auth(extension, "jwt/alice", token) == XMQ_AUTH_ALLOW,
                   "a token not on the deny list is admitted");
            expect(recheck(extension, "jwt/alice", token) == XMQ_AUTH_ALLOW,
                   "a token not on the deny list passes recheck");
            {
                std::ofstream list(path, std::ios::app);
                list << "# revoked\n" << token << "\n";
            }
            expect(auth(extension, "jwt/alice", token) == XMQ_AUTH_DENY,
                   "a revoked token is refused at CONNECT even inside the decision cache TTL");
            expect(recheck(extension, "jwt/alice", token) == XMQ_AUTH_DENY,
                   "a revoked token fails recheck");
            { std::ofstream truncate(path); }
            expect(auth(extension, "jwt/alice", token) == XMQ_AUTH_ALLOW,
                   "removing the line restores the token");
            extension.stop();
            std::error_code ignored;
            std::filesystem::remove(path, ignored);

            settings["deny_list_file"] = (path.string() + ".missing");
            JwtAuthenticator failing(host);
            expect(failing.start(), "a missing deny list is accepted at load and checked per request");
            expect(auth(failing, "jwt/alice", token) == XMQ_AUTH_SUBSYSTEM_ERROR,
                   "an unreadable deny-list file fails closed");
            failing.stop();
        }

#ifndef _WIN32
        // Introspection endpoint on loopback: active at first, then revoked. Neither answer is
        // cached, so the revocation is visible on the very next CONNECT as well as on recheck.
        {
            const Signer signer {.algorithm = "HS256", .secret = "test-secret"};
            const auto   token = makeToken(R"({"alg":"HS256","typ":"JWT"})", claimsWith(""), signer);

            const int listener = ::socket(AF_INET, SOCK_STREAM, 0);
            expect(listener >= 0, "a loopback listener can be opened");
            const int reuse = 1;
            ::setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
            sockaddr_in address {};
            address.sin_family = AF_INET;
            address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            address.sin_port = 0;
            expect(::bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0,
                   "the loopback listener binds");
            socklen_t addressSize = sizeof(address);
            ::getsockname(listener, reinterpret_cast<sockaddr*>(&address), &addressSize);
            expect(::listen(listener, 4) == 0, "the loopback listener listens");
            const auto port = ntohs(address.sin_port);

            std::string capturedRequest;
            std::thread server([listener, &capturedRequest]
            {
                for (int request = 0; request < 2; ++request)
                {
                    const int client = ::accept(listener, nullptr, nullptr);
                    if (client < 0)
                    {
                        return;
                    }
                    std::array<char, 4096> requestText {};
                    const auto received = ::read(client, requestText.data(), requestText.size() - 1);
                    if (received > 0 && request == 0)
                    {
                        capturedRequest.assign(requestText.data(), static_cast<size_t>(received));
                    }
                    const std::string body = request == 0 ? R"({"active":true})" : R"({"active":false})";
                    const std::string answer = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                                               "Content-Length: " + std::to_string(body.size()) +
                                               "\r\nConnection: close\r\n\r\n" + body;
                    ::write(client, answer.data(), answer.size());
                    ::close(client);
                }
            });

            settings = {{"algorithm", "HS256"}, {"secret", "test-secret"},
                        {"issuer", "https://idp.example.org/realms/xmq"},
                        {"audience", "xmq"}, {"cache_ttl_seconds", "60"},
                        {"introspection_url", "http://127.0.0.1:" + std::to_string(port) + "/introspect"}};
            xmq_host host {};
            host.struct_size = sizeof(host);
            host.setting = getSetting;
            host.log = logMessage;
            JwtAuthenticator extension(host);
            expect(extension.start(), "introspection settings accepted");
            expect(auth(extension, "jwt/alice", token) == XMQ_AUTH_ALLOW,
                   "an active token is admitted by introspection");
            expect(auth(extension, "jwt/alice", token) == XMQ_AUTH_DENY,
                   "a revoked token is refused by introspection on the next CONNECT");
            extension.stop();
            server.join();
            ::close(listener);
            expect(capturedRequest.find("POST ") == 0, "introspection uses POST");
            expect(capturedRequest.find("token=" + token) != std::string::npos,
                   "introspection posts the token");
        }

        // The key set over the network, which is how a provider rotates its keys. A one-shot HTTP
        // server on loopback is the documented exception to the https rule.
        {
            const std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> rsa(generateRsa(), EVP_PKEY_free);
            const auto body = jwksFor(rsa.get(), "k1");

            const int listener = ::socket(AF_INET, SOCK_STREAM, 0);
            expect(listener >= 0, "a loopback listener can be opened");
            const int reuse = 1;
            ::setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
            sockaddr_in address {};
            address.sin_family = AF_INET;
            address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            address.sin_port = 0;
            expect(::bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0,
                   "the loopback listener binds");
            socklen_t addressSize = sizeof(address);
            ::getsockname(listener, reinterpret_cast<sockaddr*>(&address), &addressSize);
            expect(::listen(listener, 4) == 0, "the loopback listener listens");
            const auto port = ntohs(address.sin_port);

            std::thread server([listener, body]
            {
                // One fetch: start() is what asks for the set, and the cache answers the rest.
                for (int request = 0; request < 1; ++request)
                {
                    const int client = ::accept(listener, nullptr, nullptr);
                    if (client < 0)
                    {
                        return;
                    }
                    std::array<char, 2048> requestText {};
                    ::read(client, requestText.data(), requestText.size());
                    const std::string answer = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                                               "Content-Length: " + std::to_string(body.size()) +
                                               "\r\nConnection: close\r\n\r\n" + body;
                    ::write(client, answer.data(), answer.size());
                    ::close(client);
                }
            });

            settings = {{"algorithm", "RS256"},
                        {"jwks_url", "http://127.0.0.1:" + std::to_string(port) + "/jwks"},
                        {"issuer", "https://idp.example.org/realms/xmq"},
                        {"audience", "xmq"}};
            const Signer signer {.algorithm = "RS256", .key = rsa.get()};
            const auto token = makeToken(R"({"alg":"RS256","kid":"k1"})", claimsWith(""), signer);

            xmq_host host {};
            host.struct_size = sizeof(host);
            host.setting = getSetting;
            host.log = logMessage;
            JwtAuthenticator extension(host);
            expect(extension.start(), "the key set is fetched at load time");
            expect(auth(extension, "jwt/alice", token) == XMQ_AUTH_ALLOW,
                   "a token is verified against a fetched key set");
            extension.stop();
            server.join();
            ::close(listener);
        }
#endif

        std::cout << "JWT tests passed\n";
        return 0;
    }
    catch (const std::exception& error)
    {
        std::cerr << "JWT test failed: " << error.what() << '\n';
        return 1;
    }
}
