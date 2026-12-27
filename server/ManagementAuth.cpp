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

#include "ManagementAuth.h"

#include <sptk5/JWT.h>
#include <sptk5/xdoc/Document.h>
#include <sptk5/net/HttpConnect.h>
#include <sptk5/net/SSLSocket.h>
#include <sptk5/net/TCPSocket.h>
#include <sptk5/net/URL.h>
#include <sptk5/net/HttpAuthentication.h>

#include <openssl/bio.h>
#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/evp.h>
#include <openssl/param_build.h>
#include <openssl/pem.h>

#ifdef XMQ_HAVE_LDAP
#include "LdapPlatform.h"
#endif

#include <algorithm>
#include <cctype>
#include <chrono>
#include <climits>
#include <cstring>
#include <ctime>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

using namespace std;
using namespace sptk;
using namespace xmq;

namespace {

// ---------------------------------------------------------------------------------------------
// Configuration helpers.
// ---------------------------------------------------------------------------------------------

std::string trimText(const std::string& value)
{
    const auto first = value.find_first_not_of(" \t\r\n");
    if (first == std::string::npos)
    {
        return {};
    }
    const auto last = value.find_last_not_of(" \t\r\n");
    return value.substr(first, last - first + 1);
}

std::string lower(std::string value)
{
    std::transform(value.begin(), value.end(), value.begin(),
                   [](const unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    return value;
}

std::string text(const WSString& value)
{
    return value.isNull() ? std::string{} : std::string(value.asString().c_str());
}

int number(const WSInteger& value, const int fallback)
{
    return value.isNull() ? fallback : static_cast<int>(value.asInteger());
}

bool flag(const WSBool& value, const bool fallback)
{
    return value.isNull() ? fallback : value.asBool();
}

bool plainHttpAllowed(const std::string& url)
{
    try
    {
        const URL parsed(url);
        if (parsed.protocol() == "https")
        {
            return true;
        }
        if (parsed.protocol() != "http")
        {
            return false;
        }
        const auto [host, port] = parsed.hostAndPort();
        (void) port;
        return parsed.username().empty() && parsed.password().empty() &&
               (host == "localhost" || host == "127.0.0.1" || host == "::1");
    }
    catch (const std::exception&)
    {
        return false;
    }
}

struct Mapping
{
    std::string source;
    std::string target;
};

struct JwtSettings
{
    std::string algorithm{"RS256"};
    std::string secret;
    std::string publicKey;
    std::string jwksUrl;
    std::string jwksCaFile;
    std::string issuer;
    std::string audience;
    std::string usernameClaim{"preferred_username"};
    std::string groupsClaim{"groups"};
    int         skewSeconds{30};
    int         timeoutSeconds{5};
};

struct LdapEndpoint
{
    std::string host;
    uint16_t    port{389};
    bool        ldaps{false};
};

struct LdapSettings
{
    LdapEndpoint endpoint;
    bool         startTls{true};
    std::string  directoryType{"ldap"};
    bool         nestedGroups{false};
    std::string  base;
    std::string  bindDn;
    std::string  bindPassword;
    std::string  userFilter;
    std::string  groupFilter;
    std::string  caFile;
    int          timeoutSeconds{3};
};

struct ParsedConfig
{
    std::string            mode{"local"};
    std::string            mappings;
    std::vector<Mapping>   mappingList;
    JwtSettings            jwt;
    LdapSettings           ldap;
};

LdapEndpoint parseEndpoint(const std::string& uri)
{
    LdapEndpoint result;
    std::string rest;
    if (uri.starts_with("ldaps://"))
    {
        result.ldaps = true;
        result.port = 636;
        rest = uri.substr(8);
    }
    else if (uri.starts_with("ldap://"))
    {
        result.ldaps = false;
        result.port = 389;
        rest = uri.substr(7);
    }
    else
    {
        throw std::invalid_argument("The configuration key 'management_auth.ldap.uri' should start with ldap:// or ldaps://.");
    }
    if (rest.find_first_of("/?#") != std::string::npos)
    {
        throw std::invalid_argument("The configuration key 'management_auth.ldap.uri' should name an endpoint without a path, query or fragment.");
    }
    std::string host;
    std::string portText;
    if (rest.starts_with('['))
    {
        const auto close = rest.find(']');
        if (close == std::string::npos)
        {
            throw std::invalid_argument("The configuration key 'management_auth.ldap.uri' has an invalid IPv6 host.");
        }
        host = rest.substr(1, close - 1);
        if (close + 1 < rest.size())
        {
            if (rest[close + 1] != ':')
            {
                throw std::invalid_argument("The configuration key 'management_auth.ldap.uri' has an invalid host and port.");
            }
            portText = rest.substr(close + 2);
        }
    }
    else
    {
        const auto colon = rest.rfind(':');
        if (colon != std::string::npos && rest.find(':') == colon)
        {
            host = rest.substr(0, colon);
            portText = rest.substr(colon + 1);
        }
        else
        {
            host = rest;
        }
    }
    if (host.empty())
    {
        throw std::invalid_argument("The configuration key 'management_auth.ldap.uri' should name a host.");
    }
    if (!portText.empty())
    {
        char*      end = nullptr;
        const long parsed = std::strtol(portText.c_str(), &end, 10);
        if (end == nullptr || *end != '\0' || parsed < 1 || parsed > 65535)
        {
            throw std::invalid_argument("The configuration key 'management_auth.ldap.uri' has an invalid port.");
        }
        result.port = static_cast<uint16_t>(parsed);
    }
    result.host = host;
    return result;
}

vector<Mapping> parseMappings(const string& mappings, const bool ldapStyle)
{
    vector<Mapping> result;
    istringstream lines(mappings);
    string line;
    while (getline(lines, line))
    {
        line = trimText(line);
        if (line.empty())
        {
            continue;
        }
        const auto separator = line.find("=>");
        if (separator == string::npos)
        {
            throw std::invalid_argument("The configuration key 'management_auth.group_mappings' needs one 'source => XMQ group' per line.");
        }
        const auto source = trimText(line.substr(0, separator));
        const auto target = trimText(line.substr(separator + 2));
        if (source.empty() || target.empty() || source.find('\0') != string::npos ||
            target.find('\0') != string::npos || target.size() > 80 ||
            target.starts_with("user:") || target == "anonymous")
        {
            throw std::invalid_argument("The configuration key 'management_auth.group_mappings' has an invalid source or XMQ group name.");
        }
        if (ldapStyle)
        {
#ifdef XMQ_HAVE_LDAP
            if (!ldap_platform::validDn(source))
            {
                throw std::invalid_argument("The configuration key 'management_auth.group_mappings' names an invalid LDAP group DN: " + source);
            }
#else
            if (source.find('=') == string::npos)
            {
                throw std::invalid_argument("The configuration key 'management_auth.group_mappings' names an invalid LDAP group DN: " + source);
            }
#endif
        }
        if (result.size() >= 64)
        {
            throw std::invalid_argument("The configuration key 'management_auth.group_mappings' has more than 64 mappings.");
        }
        result.push_back({source, target});
    }
    return result;
}

ParsedConfig parseConfig(const CManagementAuth& configuration)
{
    ParsedConfig parsed;
    const auto modeText = lower(trimText(text(configuration.m_mode)));
    parsed.mode = modeText.empty() ? "local" : modeText;
    parsed.mappings = text(configuration.m_group_mappings);

    const auto& jwt = configuration.m_jwt;
    parsed.jwt.algorithm = trimText(text(jwt.m_algorithm));
    if (parsed.jwt.algorithm.empty())
    {
        parsed.jwt.algorithm = "RS256";
    }
    parsed.jwt.secret = text(jwt.m_secret);
    parsed.jwt.publicKey = text(jwt.m_public_key);
    parsed.jwt.jwksUrl = trimText(text(jwt.m_jwks_url));
    parsed.jwt.jwksCaFile = trimText(text(jwt.m_jwks_ca_file));
    parsed.jwt.issuer = trimText(text(jwt.m_issuer));
    parsed.jwt.audience = trimText(text(jwt.m_audience));
    parsed.jwt.usernameClaim = trimText(text(jwt.m_username_claim));
    if (parsed.jwt.usernameClaim.empty())
    {
        parsed.jwt.usernameClaim = "preferred_username";
    }
    parsed.jwt.groupsClaim = trimText(text(jwt.m_groups_claim));
    if (parsed.jwt.groupsClaim.empty())
    {
        parsed.jwt.groupsClaim = "groups";
    }
    parsed.jwt.skewSeconds = number(jwt.m_clock_skew_seconds, 30);
    parsed.jwt.timeoutSeconds = number(jwt.m_timeout_seconds, 5);

    const auto& ldap = configuration.m_ldap;
    const auto uri = trimText(text(ldap.m_uri));
    if (!uri.empty())
    {
        parsed.ldap.endpoint = parseEndpoint(uri);
    }
    parsed.ldap.startTls = flag(ldap.m_start_tls, true);
    parsed.ldap.directoryType = lower(trimText(text(ldap.m_directory_type)));
    if (parsed.ldap.directoryType.empty())
    {
        parsed.ldap.directoryType = "ldap";
    }
    parsed.ldap.nestedGroups = flag(ldap.m_nested_groups, false);
    parsed.ldap.base = trimText(text(ldap.m_base));
    parsed.ldap.bindDn = trimText(text(ldap.m_bind_dn));
    parsed.ldap.bindPassword = text(ldap.m_bind_password);
    parsed.ldap.userFilter = trimText(text(ldap.m_user_filter));
    parsed.ldap.groupFilter = trimText(text(ldap.m_group_filter));
    parsed.ldap.caFile = trimText(text(ldap.m_ca_file));
    parsed.ldap.timeoutSeconds = number(ldap.m_timeout_seconds, 3);

    if (!parsed.mappings.empty())
    {
        parsed.mappingList = parseMappings(parsed.mappings, parsed.mode == "ldap");
    }
    return parsed;
}

void validateJwt(const ParsedConfig& parsed)
{
    const auto& jwt = parsed.jwt;
    if (jwt.algorithm != "HS256" && jwt.algorithm != "RS256" && jwt.algorithm != "ES256")
    {
        throw std::invalid_argument("The configuration key 'management_auth.jwt.algorithm' should be HS256, RS256 or ES256.");
    }
    if (jwt.issuer.empty())
    {
        throw std::invalid_argument("The configuration key 'management_auth.jwt.issuer' is required: without it any token signed by these keys would be accepted from anywhere.");
    }
    if (jwt.usernameClaim.empty())
    {
        throw std::invalid_argument("The configuration key 'management_auth.jwt.username_claim' should not be empty.");
    }
    if (jwt.groupsClaim.empty())
    {
        throw std::invalid_argument("The configuration key 'management_auth.jwt.groups_claim' should not be empty.");
    }
    if (jwt.skewSeconds < 0 || jwt.skewSeconds > 300)
    {
        throw std::invalid_argument("The configuration key 'management_auth.jwt.clock_skew_seconds' should be between 0 and 300.");
    }
    if (jwt.timeoutSeconds < 1 || jwt.timeoutSeconds > 60)
    {
        throw std::invalid_argument("The configuration key 'management_auth.jwt.timeout_seconds' should be between 1 and 60.");
    }
    if (jwt.algorithm == "HS256")
    {
        if (jwt.secret.empty())
        {
            throw std::invalid_argument("The configuration key 'management_auth.jwt.secret' is required for HS256.");
        }
        if (!jwt.publicKey.empty() || !jwt.jwksUrl.empty())
        {
            throw std::invalid_argument("The configuration key 'management_auth.jwt' uses HS256 with a shared secret alone; public_key and jwks_url must be empty.");
        }
    }
    else
    {
        if (!jwt.secret.empty())
        {
            throw std::invalid_argument("The configuration key 'management_auth.jwt.secret' is only used by HS256; clear it for RS256/ES256.");
        }
        if (jwt.publicKey.empty() == jwt.jwksUrl.empty())
        {
            throw std::invalid_argument("The configuration key 'management_auth.jwt' needs exactly one of public_key or jwks_url for RS256/ES256.");
        }
        if (!jwt.jwksUrl.empty() && !plainHttpAllowed(jwt.jwksUrl))
        {
            throw std::invalid_argument("The configuration key 'management_auth.jwt.jwks_url' should be an https:// URL (http:// is allowed only on loopback).");
        }
    }
}

void validateLdap(const ParsedConfig& parsed)
{
    const auto& ldap = parsed.ldap;
    if (ldap.endpoint.host.empty())
    {
        throw std::invalid_argument("The configuration key 'management_auth.ldap.uri' is required for LDAP.");
    }
    if (!ldap.endpoint.ldaps && !ldap.startTls)
    {
        throw std::invalid_argument("The configuration key 'management_auth.ldap.uri' uses ldap:// without start_tls: plaintext password binds are refused.");
    }
    if (ldap.directoryType != "ldap" && ldap.directoryType != "ad")
    {
        throw std::invalid_argument("The configuration key 'management_auth.ldap.directory_type' should be ldap or ad.");
    }
    if (ldap.base.empty())
    {
        throw std::invalid_argument("The configuration key 'management_auth.ldap.base' should not be empty.");
    }
    if (ldap.bindDn.empty() != ldap.bindPassword.empty())
    {
        throw std::invalid_argument("The configuration keys 'management_auth.ldap.bind_dn' and 'management_auth.ldap.bind_password' must both be set or both be empty.");
    }
    if (!ldap.userFilter.empty())
    {
        const auto token = ldap.userFilter.find("{username}");
        if (token == string::npos || ldap.userFilter.find("{username}", token + 10) != string::npos)
        {
            throw std::invalid_argument("The configuration key 'management_auth.ldap.user_filter' should contain exactly one {username} placeholder.");
        }
    }
    if (!ldap.groupFilter.empty() && ldap.groupFilter.find("{dn}") == string::npos &&
        ldap.groupFilter.find("{username}") == string::npos)
    {
        throw std::invalid_argument("The configuration key 'management_auth.ldap.group_filter' should contain {dn} or {username}.");
    }
    if (ldap.timeoutSeconds < 1 || ldap.timeoutSeconds > 30)
    {
        throw std::invalid_argument("The configuration key 'management_auth.ldap.timeout_seconds' should be between 1 and 30.");
    }
}

// ---------------------------------------------------------------------------------------------
// JWT/JWK helpers.
// ---------------------------------------------------------------------------------------------

using PkeyPtr = std::shared_ptr<EVP_PKEY>;

struct Jwk
{
    std::string keyId;
    std::string algorithm;
    PkeyPtr     key;
};

std::optional<std::string> base64UrlDecode(const std::string_view body)
{
    std::string decoded;
    decoded.reserve(body.size() * 3 / 4);
    unsigned int accumulator = 0;
    int          bits = 0;
    for (const char ch: body)
    {
        unsigned int value = 0;
        if (ch >= 'A' && ch <= 'Z') value = static_cast<unsigned int>(ch - 'A');
        else if (ch >= 'a' && ch <= 'z') value = static_cast<unsigned int>(ch - 'a') + 26U;
        else if (ch >= '0' && ch <= '9') value = static_cast<unsigned int>(ch - '0') + 52U;
        else if (ch == '-') value = 62U;
        else if (ch == '_') value = 63U;
        else return std::nullopt;
        accumulator = (accumulator << 6U) | value;
        bits += 6;
        if (bits >= 8)
        {
            bits -= 8;
            decoded.push_back(static_cast<char>((accumulator >> bits) & 0xFFU));
        }
    }
    if (bits >= 6 || (accumulator & ((1U << bits) - 1U)) != 0)
    {
        return std::nullopt;
    }
    return decoded;
}

PkeyPtr publicKeyFromPem(const std::string& pem)
{
    BIO* raw = BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size()));
    if (raw == nullptr)
    {
        return {};
    }
    const std::unique_ptr<BIO, decltype(&BIO_free)> bio(raw, BIO_free);
    EVP_PKEY* key = PEM_read_bio_PUBKEY(bio.get(), nullptr, nullptr, nullptr);
    return PkeyPtr(key, EVP_PKEY_free);
}

std::string publicKeyPem(EVP_PKEY* key)
{
    if (!key)
    {
        throw std::runtime_error("public key is missing");
    }
    const std::unique_ptr<BIO, decltype(&BIO_free)> bio(BIO_new(BIO_s_mem()), BIO_free);
    if (!bio || PEM_write_bio_PUBKEY(bio.get(), key) != 1)
    {
        throw std::runtime_error("public key serialization failed");
    }
    char*      data = nullptr;
    const long length = BIO_get_mem_data(bio.get(), &data);
    if (length <= 0 || !data)
    {
        throw std::runtime_error("public key serialization failed");
    }
    return {data, static_cast<size_t>(length)};
}

PkeyPtr publicKeyFromParameters(const char* algorithm, OSSL_PARAM* parameters)
{
    const std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> context(
        EVP_PKEY_CTX_new_from_name(nullptr, algorithm, nullptr), EVP_PKEY_CTX_free);
    if (!context || EVP_PKEY_fromdata_init(context.get()) != 1)
    {
        return {};
    }
    EVP_PKEY* rawKey = nullptr;
    const auto imported = EVP_PKEY_fromdata(context.get(), &rawKey, EVP_PKEY_PUBLIC_KEY, parameters);
    PkeyPtr key(rawKey, EVP_PKEY_free);
    if (imported != 1 || !key)
    {
        return {};
    }
    const std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> check(
        EVP_PKEY_CTX_new_from_pkey(nullptr, key.get(), nullptr), EVP_PKEY_CTX_free);
    if (!check || EVP_PKEY_public_check(check.get()) != 1)
    {
        return {};
    }
    return key;
}

PkeyPtr rsaKeyFromJwk(const std::string_view modulus, const std::string_view exponent)
{
    const auto n = base64UrlDecode(modulus);
    const auto e = base64UrlDecode(exponent);
    if (!n || !e || n->empty() || e->empty())
    {
        return {};
    }
    const std::unique_ptr<BIGNUM, decltype(&BN_free)> modulusNumber(
        BN_bin2bn(reinterpret_cast<const unsigned char*>(n->data()), static_cast<int>(n->size()), nullptr),
        BN_free);
    const std::unique_ptr<BIGNUM, decltype(&BN_free)> exponentNumber(
        BN_bin2bn(reinterpret_cast<const unsigned char*>(e->data()), static_cast<int>(e->size()), nullptr),
        BN_free);
    const std::unique_ptr<OSSL_PARAM_BLD, decltype(&OSSL_PARAM_BLD_free)> builder(
        OSSL_PARAM_BLD_new(), OSSL_PARAM_BLD_free);
    if (!modulusNumber || !exponentNumber || !builder ||
        OSSL_PARAM_BLD_push_BN(builder.get(), OSSL_PKEY_PARAM_RSA_N, modulusNumber.get()) != 1 ||
        OSSL_PARAM_BLD_push_BN(builder.get(), OSSL_PKEY_PARAM_RSA_E, exponentNumber.get()) != 1)
    {
        return {};
    }
    const std::unique_ptr<OSSL_PARAM, decltype(&OSSL_PARAM_free)> parameters(
        OSSL_PARAM_BLD_to_param(builder.get()), OSSL_PARAM_free);
    if (!parameters)
    {
        return {};
    }
    return publicKeyFromParameters("RSA", parameters.get());
}

PkeyPtr ecKeyFromJwk(const std::string_view curve, const std::string_view x, const std::string_view y)
{
    if (curve != "P-256")
    {
        return {};
    }
    const auto xBytes = base64UrlDecode(x);
    const auto yBytes = base64UrlDecode(y);
    if (!xBytes || !yBytes || xBytes->size() != 32 || yBytes->size() != 32)
    {
        return {};
    }
    std::string point;
    point.reserve(65);
    point.push_back(0x04);
    point += *xBytes;
    point += *yBytes;
    char group[] = "prime256v1";
    OSSL_PARAM parameters[] {
        OSSL_PARAM_construct_utf8_string(OSSL_PKEY_PARAM_GROUP_NAME, group, 0),
        OSSL_PARAM_construct_octet_string(OSSL_PKEY_PARAM_PUB_KEY, point.data(), point.size()),
        OSSL_PARAM_construct_end()
    };
    return publicKeyFromParameters("EC", parameters);
}

std::string jwkString(const xdoc::SNode& node, const char* name)
{
    if (!node || node->type() != xdoc::Node::Type::Object)
    {
        return {};
    }
    const auto child = node->findFirst(name, xdoc::SearchMode::ImmediateChild);
    const auto value = child ? child->textValue() : std::nullopt;
    return value ? std::string(*value) : std::string{};
}

std::vector<Jwk> keysFromJwks(const xdoc::SNode& document)
{
    std::vector<Jwk> keys;
    if (!document || document->type() != xdoc::Node::Type::Object)
    {
        return keys;
    }
    const auto list = document->findFirst("keys", xdoc::SearchMode::ImmediateChild);
    if (!list || list->type() != xdoc::Node::Type::Array)
    {
        return keys;
    }
    for (const auto& entry: list->nodes())
    {
        if (entry->type() != xdoc::Node::Type::Object)
        {
            continue;
        }
        const auto keyType = jwkString(entry, "kty");
        const auto use = jwkString(entry, "use");
        if (!use.empty() && use != "sig")
        {
            continue;
        }
        Jwk key;
        key.keyId = jwkString(entry, "kid");
        key.algorithm = jwkString(entry, "alg");
        if (keyType == "RSA")
        {
            key.key = rsaKeyFromJwk(jwkString(entry, "n"), jwkString(entry, "e"));
        }
        else if (keyType == "EC")
        {
            key.key = ecKeyFromJwk(jwkString(entry, "crv"), jwkString(entry, "x"), jwkString(entry, "y"));
        }
        if (key.key)
        {
            keys.push_back(std::move(key));
        }
    }
    return keys;
}

std::optional<std::string> httpsGet(const std::string& url, const std::string& caFile,
                                    const int timeoutSeconds, std::string& error)
{
    error.clear();
    try
    {
        if (timeoutSeconds <= 0)
        {
            throw std::runtime_error("invalid JWKS timeout");
        }
        const URL parsed(url);
        const auto scheme = parsed.protocol();
        if (scheme != "https" && scheme != "http")
        {
            throw std::runtime_error("JWKS URL must use HTTP or HTTPS");
        }
        auto [host, port] = parsed.hostAndPort();
        if (host.empty() || !parsed.username().empty() || !parsed.password().empty())
        {
            throw std::runtime_error("JWKS URL requires a host without credentials");
        }
        if (host.find(':') != std::string::npos)
        {
            throw std::runtime_error("IPv6 is not supported by SPTK TCP connect");
        }
        if (port == 0)
        {
            port = scheme == "https" ? 443 : 80;
        }
        if (!plainHttpAllowed(url))
        {
            throw std::runtime_error("JWKS URL must use HTTPS outside loopback");
        }
        const auto path = parsed.requestTarget();
        const auto deadline = chrono::steady_clock::now() + chrono::seconds(timeoutSeconds);
        const auto remaining = [&]()
        {
            const auto time = chrono::duration_cast<chrono::milliseconds>(deadline - chrono::steady_clock::now());
            if (time.count() <= 0)
            {
                throw std::runtime_error("JWKS request deadline exceeded");
            }
            return time;
        };
        std::shared_ptr<TCPSocket> socket;
        if (scheme == "https")
        {
            auto tls = std::make_shared<SSLSocket>();
            tls->configureClientVerification(String(host), String(caFile));
            socket = std::move(tls);
        }
        else
        {
            socket = std::make_shared<TCPSocket>();
        }
        socket->open(Host(host, static_cast<uint16_t>(port)), Socket::OpenMode::CONNECT, false, remaining());
        HttpConnect request(socket);
        request.setResponseLimits(64 * 1024, 4 * 1024 * 1024);
        request.requestHeaders()["Accept"] = "application/json";
        request.requestHeaders()["Accept-Encoding"] = "identity";
        request.requestHeaders()["Connection"] = "close";
        Buffer body;
        const auto status = request.cmd_get(String(path), HttpParams(), body, nullptr, remaining());
        socket->close();
        if (status != 200)
        {
            throw std::runtime_error("JWKS endpoint answered HTTP " + std::to_string(status));
        }
        return body.bytes() ? std::string(body.c_str(), body.bytes()) : std::string{};
    }
    catch (const std::exception& exception)
    {
        error = exception.what();
        return std::nullopt;
    }
}

std::string jwksKeyPem(const JwtSettings& settings, const std::string& algorithm,
                       const std::string& keyId)
{
    if (!settings.publicKey.empty())
    {
        const auto key = publicKeyFromPem(settings.publicKey);
        if (!key)
        {
            throw std::runtime_error("the configured public key cannot be read");
        }
        return publicKeyPem(key.get());
    }

    std::string transportError;
    const auto body = httpsGet(settings.jwksUrl, settings.jwksCaFile, settings.timeoutSeconds, transportError);
    if (!body)
    {
        throw std::runtime_error("JWKS is unavailable: " + transportError);
    }
    xdoc::Document document;
    try
    {
        document.load(Buffer(*body));
    }
    catch (const std::exception&)
    {
        throw std::runtime_error("the JWKS answer is not valid JSON");
    }
    if (document.root()->type() != xdoc::Node::Type::Object)
    {
        throw std::runtime_error("the JWKS answer is not a JSON object");
    }
    auto keys = keysFromJwks(document.root());
    if (keys.empty())
    {
        throw std::runtime_error("the JWKS answer holds no signing keys");
    }
    for (const auto& key: keys)
    {
        if (!keyId.empty() && key.keyId != keyId)
        {
            continue;
        }
        if (!key.algorithm.empty() && key.algorithm != algorithm)
        {
            continue;
        }
        if (key.key)
        {
            return publicKeyPem(key.key.get());
        }
    }
    throw std::runtime_error("no key in the JWKS matches this token");
}

xdoc::SNode findClaim(const xdoc::SNode& root, const std::string_view path)
{
    if (!root || root->type() != xdoc::Node::Type::Object || path.empty())
    {
        return {};
    }
    std::vector<String> names;
    size_t start = 0;
    while (start <= path.size())
    {
        const auto end = path.find('.', start);
        const auto part = path.substr(start, end == std::string_view::npos ? path.size() - start : end - start);
        if (part.empty())
        {
            return {};
        }
        names.emplace_back(part.data(), part.size());
        if (end == std::string_view::npos)
        {
            break;
        }
        start = end + 1;
    }
    const auto nodes = root->select(xdoc::Node::childXPath(names));
    return nodes.empty() ? xdoc::SNode{} : nodes.front();
}

std::string claimString(const xdoc::SNode& root, const std::string_view path)
{
    const auto node = findClaim(root, path);
    const auto value = node ? node->textValue() : std::nullopt;
    return value ? std::string(*value) : std::string{};
}

bool claimNumber(const xdoc::SNode& root, const std::string_view path, int64_t& result)
{
    const auto node = findClaim(root, path);
    const auto value = node ? node->integerValue() : std::nullopt;
    if (!value)
    {
        return false;
    }
    result = *value;
    return true;
}

std::vector<std::string> claimStrings(const xdoc::SNode& root, const std::string_view path)
{
    std::vector<std::string> result;
    const auto node = findClaim(root, path);
    if (!node)
    {
        return result;
    }
    for (const auto& value: node->textValues())
    {
        result.emplace_back(value.c_str());
    }
    return result;
}

std::vector<std::string> mapClaimGroups(const std::vector<Mapping>& mappings,
                                        const std::vector<std::string>& rawGroups)
{
    if (mappings.empty())
    {
        return rawGroups;
    }
    std::vector<std::string> groups;
    for (const auto& mapping: mappings)
    {
        if (std::find(rawGroups.begin(), rawGroups.end(), mapping.source) == rawGroups.end())
        {
            continue;
        }
        if (std::find(groups.begin(), groups.end(), mapping.target) == groups.end())
        {
            groups.push_back(mapping.target);
        }
    }
    return groups;
}

// ---------------------------------------------------------------------------------------------
// LDAP helpers.
// ---------------------------------------------------------------------------------------------

#ifdef XMQ_HAVE_LDAP
std::string escapeFilter(const std::string_view value)
{
    constexpr char hex[] = "0123456789abcdef";
    std::string result;
    for (const unsigned char byte: value)
    {
        if (byte == 0 || byte == '(' || byte == ')' || byte == '*' || byte == '\\' || byte >= 128)
        {
            result += '\\';
            result += hex[byte >> 4];
            result += hex[byte & 15];
        }
        else
        {
            result += static_cast<char>(byte);
        }
    }
    return result;
}

void substitute(std::string& text, const std::string_view token, const std::string& escaped)
{
    size_t position = 0;
    while ((position = text.find(token, position)) != std::string::npos)
    {
        text.replace(position, token.size(), escaped);
        position += escaped.size();
    }
}

void checkLdap(const int code, const char* operation)
{
    if (code != LDAP_SUCCESS)
    {
        throw std::runtime_error(std::string(operation) + ": " + ldap_platform::error(static_cast<unsigned long>(code)));
    }
}

void connectLdap(ldap_platform::Session& session, const LdapSettings& settings)
{
    checkLdap(ldap_platform::open(session, settings.endpoint.host, settings.endpoint.port,
                                 settings.endpoint.ldaps, static_cast<unsigned>(settings.timeoutSeconds),
                                 settings.caFile),
              "LDAP initialize");
    if (!settings.endpoint.ldaps && settings.startTls)
    {
        checkLdap(ldap_platform::startTls(session, static_cast<unsigned>(settings.timeoutSeconds)), "LDAP StartTLS");
    }
}
#endif

} // namespace

void ManagementAuth::validateConfiguration(const CManagementAuth& configuration)
{
    const auto parsed = parseConfig(configuration);
    if (parsed.mode != "local" && parsed.mode != "jwt" && parsed.mode != "ldap")
    {
        throw std::invalid_argument("The configuration key 'management_auth.mode' should be local, jwt or ldap.");
    }
    if (parsed.mode == "jwt")
    {
        validateJwt(parsed);
    }
    else if (parsed.mode == "ldap")
    {
        validateLdap(parsed);
    }
}

std::string ManagementAuth::mode(const CManagementAuth& configuration)
{
    const auto configured = lower(trimText(text(configuration.m_mode)));
    return configured.empty() ? "local" : configured;
}

bool ManagementAuth::hasJwtShape(const std::string_view token)
{
    const auto first = token.find('.');
    const auto second = first == std::string_view::npos ? first : token.find('.', first + 1);
    return first != std::string_view::npos && first != 0 && second != std::string_view::npos &&
           second != first + 1 && token.find('.', second + 1) == std::string_view::npos;
}

std::vector<std::string> ManagementAuth::mapGroups(const std::string& mappings,
                                                   const std::vector<std::string>& rawGroups)
{
    const auto parsed = parseMappings(mappings, false);
    return mapClaimGroups(parsed, rawGroups);
}

ManagementIdentity ManagementAuth::authenticateJwt(const CManagementAuth& configuration,
                                                   HttpAuthentication* authentication,
                                                   const std::string& presentedUsername,
                                                   const std::string& presentedPassword)
{
    (void) presentedUsername;
    ParsedConfig parsed;
    try
    {
        parsed = parseConfig(configuration);
        validateJwt(parsed);
    }
    catch (const std::invalid_argument& e)
    {
        throw Exception(std::string("JWT login failed: ") + e.what());
    }

    std::string token;
    if (authentication != nullptr && authentication->type() == HttpAuthentication::Type::BEARER)
    {
        std::string header = trimText(authentication->getHeader().c_str());
        const auto separator = header.find_first_of(" \t");
        if (separator != std::string::npos)
        {
            token = trimText(header.substr(separator + 1));
        }
    }
    if (token.empty())
    {
        if (hasJwtShape(presentedPassword))
        {
            token = presentedPassword;
        }
        else
        {
            throw Exception("JWT login failed: no bearer token in the request");
        }
    }
    if (!hasJwtShape(token))
    {
        throw Exception("JWT login failed: the token is not a JWT");
    }

    const auto& settings = parsed.jwt;
    std::string tokenAlgorithm;
    std::string keyId;
    try
    {
        JWT probe;
        xdoc::Document headerDocument;
        probe.decode(token.c_str(), "", &headerDocument);
        const auto root = headerDocument.root();
        if (root)
        {
            const auto algNode = root->findFirst("alg", xdoc::SearchMode::ImmediateChild);
            tokenAlgorithm = algNode && algNode->textValue() ? std::string(*algNode->textValue()) : std::string{};
            const auto kidNode = root->findFirst("kid", xdoc::SearchMode::ImmediateChild);
            keyId = kidNode && kidNode->textValue() ? std::string(*kidNode->textValue()) : std::string{};
        }
    }
    catch (const std::exception& e)
    {
        throw Exception(std::string("JWT login failed: malformed token: ") + e.what());
    }
    if (tokenAlgorithm != settings.algorithm)
    {
        throw Exception("JWT login failed: token algorithm '" + tokenAlgorithm +
                        "' does not match configured '" + settings.algorithm + "'");
    }

    std::string verificationKey;
    try
    {
        if (settings.algorithm == "HS256")
        {
            if (settings.secret.empty())
            {
                throw std::runtime_error("the shared secret is not configured");
            }
            verificationKey = settings.secret;
        }
        else
        {
            verificationKey = jwksKeyPem(settings, settings.algorithm, keyId);
        }
    }
    catch (const std::exception& e)
    {
        throw Exception(std::string("JWT login failed: ") + e.what());
    }
    if (verificationKey.empty())
    {
        throw Exception("JWT login failed: the verification key is empty");
    }

    JWT jwt;
    try
    {
        const auto expected = JWT::str_alg(settings.algorithm.c_str());
        if (expected == JWT::Algorithm::INVAL || expected == JWT::Algorithm::NONE)
        {
            throw std::runtime_error("unsupported algorithm");
        }
        jwt.decode(token.c_str(), verificationKey, expected);
    }
    catch (const std::exception& e)
    {
        throw Exception(std::string("JWT login failed: ") + e.what());
    }

    const auto claims = jwt.grants.root();
    if (!claims || claims->type() != xdoc::Node::Type::Object)
    {
        throw Exception("JWT login failed: token has no claims object");
    }
    const auto now = static_cast<int64_t>(std::time(nullptr));
    int64_t expiry = 0;
    if (!claimNumber(claims, "exp", expiry) || expiry <= now - settings.skewSeconds)
    {
        throw Exception("JWT login failed: token is expired or has no expiry");
    }
    int64_t notBefore = 0;
    if (claimNumber(claims, "nbf", notBefore) && notBefore > now + settings.skewSeconds)
    {
        throw Exception("JWT login failed: token is not valid yet");
    }
    if (!settings.issuer.empty())
    {
        const auto issuer = claimString(claims, "iss");
        if (issuer != settings.issuer)
        {
            throw Exception("JWT login failed: token issuer does not match the configured issuer");
        }
    }
    if (!settings.audience.empty())
    {
        const auto audiences = claimStrings(claims, "aud");
        if (std::find(audiences.begin(), audiences.end(), settings.audience) == audiences.end())
        {
            throw Exception("JWT login failed: token audience does not match the configured audience");
        }
    }

    auto username = claimString(claims, settings.usernameClaim);
    if (username.empty() && settings.usernameClaim != "sub")
    {
        username = claimString(claims, "sub");
    }
    if (username.empty())
    {
        throw Exception("JWT login failed: token has no username in claim '" + settings.usernameClaim + "'");
    }
    if (username.size() > 80 || username.find_first_of("\r\n") != std::string::npos || username.find('\0') != std::string::npos)
    {
        throw Exception("JWT login failed: token username is not a valid account name");
    }

    const auto rawGroups = claimStrings(claims, settings.groupsClaim);
    ManagementIdentity identity;
    identity.username = std::move(username);
    identity.groups = mapClaimGroups(parsed.mappingList, rawGroups);
    identity.source = "jwt";
    return identity;
}

ManagementIdentity ManagementAuth::authenticateLdap(const CManagementAuth& configuration,
                                                    const std::string& username,
                                                    const std::string& password)
{
    ParsedConfig parsed;
    try
    {
        parsed = parseConfig(configuration);
        validateLdap(parsed);
    }
    catch (const std::invalid_argument& e)
    {
        throw Exception(std::string("LDAP login failed: ") + e.what());
    }
    if (username.empty() || password.empty())
    {
        throw Exception("LDAP login failed: username and password are required");
    }
    if (username.size() > 80 || username.find_first_of("\r\n") != std::string::npos || username.find('\0') != std::string::npos)
    {
        throw Exception("LDAP login failed: username is not a valid account name");
    }

#ifdef XMQ_HAVE_LDAP
    const auto& settings = parsed.ldap;
    try
    {
        ldap_platform::Session search;
        connectLdap(search, settings);
        checkLdap(ldap_platform::bind(search, settings.bindDn, settings.bindPassword), "LDAP search-account bind");

        std::string filter = settings.userFilter;
        if (filter.empty())
        {
            if (settings.directoryType == "ad")
            {
                filter = username.find('@') == std::string::npos ? "(sAMAccountName={username})"
                                                                 : "(userPrincipalName={username})";
            }
            else
            {
                filter = "(uid={username})";
            }
        }
        substitute(filter, "{username}", escapeFilter(username));

        LDAPMessage* rawResult = nullptr;
        char         noAttributes[] = "1.1";
        char*        attributes[] = {noAttributes, nullptr};
        const auto   searchCode = ldap_platform::search(search, settings.base, LDAP_SCOPE_SUBTREE, filter,
                                                        attributes, 2, static_cast<unsigned>(settings.timeoutSeconds), &rawResult);
        const std::unique_ptr<LDAPMessage, decltype(&ldap_platform::freeMessage)> result(rawResult, ldap_platform::freeMessage);
        if (searchCode == LDAP_SIZELIMIT_EXCEEDED)
        {
            throw Exception("LDAP login failed: invalid username or password");
        }
        checkLdap(searchCode, "LDAP user search");
        const auto count = ldap_platform::countEntries(search, result.get());
        if (count != 1)
        {
            throw Exception("LDAP login failed: invalid username or password");
        }
        const auto dn = ldap_platform::entryDn(search, ldap_platform::firstEntry(search, result.get()));
        if (dn.empty())
        {
            throw std::runtime_error("LDAP user search returned no DN");
        }

        ldap_platform::Session user;
        connectLdap(user, settings);
        const auto bindCode = ldap_platform::bind(user, dn, password);
        if (bindCode == LDAP_INVALID_CREDENTIALS)
        {
            throw Exception("LDAP login failed: invalid username or password");
        }
        checkLdap(bindCode, "LDAP user bind");

        std::string groupFilter = settings.groupFilter;
        if (groupFilter.empty())
        {
            groupFilter = settings.directoryType == "ad" && settings.nestedGroups
                              ? "(member:1.2.840.113556.1.4.1941:={dn})"
                              : "(member={dn})";
        }
        substitute(groupFilter, "{dn}", escapeFilter(dn));
        substitute(groupFilter, "{username}", escapeFilter(username));

        std::vector<std::string> groups;
        for (const auto& mapping: parsed.mappingList)
        {
            LDAPMessage* membershipRaw = nullptr;
            const auto membershipCode = ldap_platform::search(search, mapping.source, LDAP_SCOPE_BASE,
                                                              groupFilter, attributes, 1,
                                                              static_cast<unsigned>(settings.timeoutSeconds),
                                                              &membershipRaw);
            const std::unique_ptr<LDAPMessage, decltype(&ldap_platform::freeMessage)> membership(
                membershipRaw, ldap_platform::freeMessage);
            checkLdap(membershipCode, "LDAP group membership search");
            if (ldap_platform::countEntries(search, membership.get()) == 1 &&
                std::find(groups.begin(), groups.end(), mapping.target) == groups.end())
            {
                groups.push_back(mapping.target);
            }
        }

        ManagementIdentity identity;
        identity.username = username;
        identity.groups = std::move(groups);
        identity.source = "ldap";
        return identity;
    }
    catch (const Exception&)
    {
        throw;
    }
    catch (const std::exception& e)
    {
        throw Exception(std::string("LDAP login failed: ") + e.what());
    }
#else
    throw Exception("LDAP login failed: LDAP support is not built into this server");
#endif
}
