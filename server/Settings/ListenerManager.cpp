/*
╔══════════════════════════════════════════════════════════════════════════════╗
║                       XMQ Message QUEUE                                      ║
╟──────────────────────────────────────────────────────────────────────────────╢
║  copyright            © 1999-2026 by Alexey Parshin                          ║
║  email                alexeyp@gmail.com                                      ║
║  code review                                                                 ║
╟──────────────────────────────────────────────────────────────────────────────╢
║  This Source Code Form is subject to the terms of the Mozilla Public         ║
║  License, v. 2.0. If a copy of the MPL was not distributed with this         ║
║  file, You can obtain one at https://mozilla.org/MPL/2.0/.                   ║
╚══════════════════════════════════════════════════════════════════════════════╝
*/

#include "ListenerManager.h"
#include "Settings.h"
#include "common/IpWhitelist.h"
#include "common/ListenerPort.h"

#include <filesystem>

#ifndef _WIN32
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/un.h>
#else
#include <ws2tcpip.h>
#endif

using namespace std;
using namespace sptk;
using namespace xmq;

namespace xmq {

namespace {

/// How an error about one listener identifies it: its name, protocol and address.
std::string listenerLabel(const CListener& listener)
{
    const auto name = string(listener.m_name.asString());
    auto       protocol = string(listener.m_protocol.asString().toUpperCase());
    if (protocol.empty())
    {
        protocol = "listener";
    }
    string address;
    if (const auto path = listener.m_path.asString(); !path.empty())
    {
        address = "socket " + string(path);
    }
    else if (!listener.m_port.isNull())
    {
        address = "port " + to_string(listener.m_port.asInteger());
    }
    else
    {
        address = "no address";
    }
    return "Listener '" + name + "' (" + protocol + " " + address + "): ";
}

bool isValidIpv4(const std::string& text)
{
    in_addr address {};
    return inet_pton(AF_INET, text.c_str(), &address) == 1;
}

bool isValidIpv6(const std::string& text)
{
    in6_addr address {};
    return inet_pton(AF_INET6, text.c_str(), &address) == 1;
}

/// Whether a configured URL names a supported scheme and carries a host. The check is the same
/// one CertificateRevocation.cpp applies at fetch time - http:// or https://, nothing else - so a
/// value that the loader accepts is a value the fetcher will attempt.
bool isValidHttpUrl(const std::string& text)
{
    const auto lowered = text.length() >= 8
                             ? String(text.substr(0, 8)).toLowerCase()
                             : String();
    if (lowered != "http://" && lowered != "https://")
    {
        return false;
    }

    const auto hostEnd = text.find_first_of("/?#", 8);
    const auto host = hostEnd == std::string::npos ? text.substr(8) : text.substr(8, hostEnd - 8);
    if (host.empty())
    {
        return false;
    }
    // An IPv6 literal is allowed: [::1]:8883. The bracket check is textual - the fetch path
    // splits it the same way.
    if (host.starts_with('['))
    {
        return host.find(']') != std::string::npos;
    }
    return host.find_first_of(" \t\r\n/?#\\") == std::string::npos;
}

/// A CRL source is a URL or a file path, exactly as the fetch path reads it: the two schemes are
/// URLs, anything else is a path. A path that names nothing is left to fail at the fetch, which
/// is the same one line the refresh cycle logs; a scheme that is not http(s) is refused here.
bool isValidCrlSource(const std::string& text)
{
    if (text.empty())
    {
        return true;
    }
    const auto lowered = text.length() >= 8
                             ? String(text.substr(0, 8)).toLowerCase()
                             : String();
    if (lowered == "http://" || lowered == "https://")
    {
        return isValidHttpUrl(text);
    }
    return text.find_first_of(" \t\r\n\\") == std::string::npos;
}

/// The refresh interval as seconds, or -1 when it is not a non-negative integer. An empty value
/// is the absent field: 0, the library's default interval.
int ocspRefreshSecondsOf(const std::string& value)
{
    const auto text = String(value).trim();
    if (text.empty())
    {
        return 0;
    }
    auto       isNumber = true;
    for (const auto character: text)
    {
        isNumber = isNumber && character >= '0' && character <= '9';
    }
    if (!isNumber)
    {
        return -1;
    }
    return static_cast<int>(text.toInt());
}

} // namespace

void validateOcspUrlValue(const std::string& value, const std::string& key)
{
    if (value.empty() || isValidHttpUrl(value))
    {
        return;
    }
    throw std::invalid_argument("The configuration key '" + key +
                                "' should be an http:// or https:// URL.");
}

void validateCrlUrlValue(const std::string& value, const std::string& key)
{
    if (isValidCrlSource(value))
    {
        return;
    }
    throw std::invalid_argument("The configuration key '" + key +
                                "' should be an http:// or https:// URL or a file path.");
}

void validateOcspRefreshSecondsValue(const std::string& value, const std::string& key)
{
    if (ocspRefreshSecondsOf(value) != -1)
    {
        return;
    }
    throw std::invalid_argument("The configuration key '" + key +
                                "' should be a non-negative integer number of seconds.");
}

void validateListenerSecurityFields(const CListener& listener, const std::string& keyPrefix)
{
    const auto context = listenerLabel(listener);

    // max_qos: the highest QoS a client on this listener may publish at. Absent inherits the
    // global server_limits.max_qos, so only a set value is bounded here.
    if (!listener.m_max_qos.isNull())
    {
        const auto value = listener.m_max_qos.asInteger();
        if (value < 0 || value > 2)
        {
            throw invalid_argument(context + "configuration key '" + keyPrefix +
                                   ".max_qos' must be between 0 and 2.");
        }
    }

    // max_topic_alias_broker: the broker-created outbound topic-alias ceiling. Absent uses the
    // Mosquitto default of 10; 0 disables broker-created aliases, 65535 is the protocol maximum.
    if (!listener.m_max_topic_alias_broker.isNull())
    {
        const auto value = listener.m_max_topic_alias_broker.asInteger();
        if (value < 0 || value > 65535)
        {
            throw invalid_argument(context + "configuration key '" + keyPrefix +
                                   ".max_topic_alias_broker' must be between 0 and 65535.");
        }
    }

    // socket_domain: empty keeps the existing IPv4 listener behaviour; "ipv4" and "ipv6" select
    // one address family. A Unix-domain listener has no address family, and an IPv4 allow list
    // cannot judge an IPv6 client - both are refused rather than silently ignored.
    if (!listener.m_socket_domain.isNull())
    {
        const auto text = string(listener.m_socket_domain.asString());
        if (!text.empty() && text != "ipv4" && text != "ipv6")
        {
            throw invalid_argument(context + "configuration key '" + keyPrefix +
                                   ".socket_domain' should be empty, \"ipv4\" or \"ipv6\".");
        }
        if (!text.empty() && !listener.m_path.asString().empty())
        {
            throw invalid_argument(context + "configuration key '" + keyPrefix +
                                   ".socket_domain' is set on a Unix-domain socket listener. A "
                                   "Unix-domain socket has no address family; leave it empty.");
        }
        if (text == "ipv6" && !listener.m_whitelist.asString().empty())
        {
            throw invalid_argument(context + "configuration key '" + keyPrefix +
                                   ".whitelist' is an IPv4 allow list and cannot judge an IPv6 "
                                   "listener; leave it empty on a socket_domain \"ipv6\" listener.");
        }
    }

    // protocol_versions: empty accepts every version; otherwise a comma-separated list of the
    // MQTT versions 3, 4 and 5, each once. Split the way the IP white list is, so a trailing or
    // doubled comma is an empty entry and refused rather than silently dropped.
    if (!listener.m_protocol_versions.isNull())
    {
        const string text = listener.m_protocol_versions.asString();
        if (!text.empty())
        {
            bool seen[6] = {};
            size_t begin = 0;
            while (begin <= text.size())
            {
                const auto comma = text.find(',', begin);
                const auto token = text.substr(begin, comma == string::npos ? string::npos : comma - begin);
                if (token != "3" && token != "4" && token != "5")
                {
                    throw invalid_argument("The configuration key '" + keyPrefix + ".protocol_versions' should be "
                                           "empty or a comma-separated list of the MQTT versions 3, 4 and 5, "
                                           "without repeats, for example \"4,5\".");
                }
                const auto version = static_cast<size_t>(token[0] - '0');
                if (seen[version])
                {
                    throw invalid_argument("The configuration key '" + keyPrefix + ".protocol_versions' repeats "
                                           "version " + token + ".");
                }
                seen[version] = true;
                if (comma == string::npos)
                {
                    break;
                }
                begin = comma + 1;
            }
        }
    }

    // clientid_prefixes: empty places no restriction; otherwise non-empty prefixes without spaces.
    // Spaces around an entry are ignored, as in the white list, but a space inside a prefix is not
    // a prefix a client id can be matched against unambiguously.
    if (!listener.m_clientid_prefixes.isNull())
    {
        const string text = listener.m_clientid_prefixes.asString();
        if (!text.empty())
        {
            size_t begin = 0;
            while (begin <= text.size())
            {
                const auto comma = text.find(',', begin);
                auto token = text.substr(begin, comma == string::npos ? string::npos : comma - begin);
                const auto first = token.find_first_not_of(" \t\r\n");
                const auto last = token.find_last_not_of(" \t\r\n");
                token = first == string::npos ? string() : token.substr(first, last - first + 1);
                if (token.empty())
                {
                    throw invalid_argument("The configuration key '" + keyPrefix + ".clientid_prefixes' has an empty "
                                           "prefix. Enter comma-separated client id prefixes, for example \"dev-,test-\", "
                                           "or leave it empty to accept any client id.");
                }
                if (token.find_first_of(" \t\r\n") != string::npos)
                {
                    throw invalid_argument("The configuration key '" + keyPrefix + ".clientid_prefixes' prefix '" +
                                           token + "' contains a space.");
                }
                if (comma == string::npos)
                {
                    break;
                }
                begin = comma + 1;
            }
        }
    }

    // mount_point: a topic prefix that isolates this listener's clients. Empty mounts nothing. A
    // value must be a single topic-level prefix: no whitespace (a space would split the prefix from
    // the topic), no MQTT wildcard ('#' or '+', which would make the mount itself match more than
    // one topic), and no leading '$' (a reserved topic may not be mounted under). A trailing '/'
    // is allowed and kept: Mosquitto-style, "tenant1/" + "a" mounts to "tenant1/a", so the
    // operator may write the prefix either with or without the separator.
    if (!listener.m_mount_point.isNull())
    {
        const string mount = listener.m_mount_point.asString();
        if (!mount.empty())
        {
            if (mount.find_first_of(" \t\r\n") != string::npos)
            {
                throw invalid_argument("The configuration key '" + keyPrefix + ".mount_point' must not contain "
                                       "whitespace. Enter a topic prefix such as \"tenant1\" or \"tenant1/\".");
            }
            if (mount.find_first_of("#+") != string::npos)
            {
                throw invalid_argument("The configuration key '" + keyPrefix + ".mount_point' must not contain "
                                       "the wildcards '#' or '+'. Enter a single topic prefix.");
            }
            if (mount.starts_with('$'))
            {
                throw invalid_argument("The configuration key '" + keyPrefix + ".mount_point' must not start with "
                                       "'$'. A reserved topic may not be mounted under.");
            }
        }
    }
}

void validateListenerTlsFields(const CListener& listener, const std::string& keyPrefix)
{
    const auto certfile = listener.m_certfile.asString();
    const auto keyfile = listener.m_keyfile.asString();
    const auto hasCertfile = !listener.m_certfile.isNull() && !certfile.empty();
    const auto hasKeyfile = !listener.m_keyfile.isNull() && !keyfile.empty();

    // A TLS file on a plain listener is a mistake nobody sees at run time: the port never offers
    // TLS, so the file is never read and nothing ever tells the operator it was ignored. This is
    // checked first: a file that applies to no protocol at all is the more fundamental mistake,
    // and naming it says more than the pair check would.
    const auto protocol = listener.m_protocol.asString().toUpperCase();
    if (protocol != "MQTT+SSL" && protocol != "MQTT+WSS")
    {
        const auto hasTlsFile = !listener.m_certfile.isNull() || !listener.m_keyfile.isNull() ||
                                !listener.m_cafile.isNull() || !listener.m_crlfile.isNull();
        if (hasTlsFile)
        {
            const auto article = !protocol.empty() && std::string("AEIOU").find(protocol[0]) != std::string::npos
                                     ? "an "
                                     : "a ";
            throw invalid_argument("The configuration key '" + keyPrefix +
                                   "' sets TLS files (certfile, keyfile, cafile or crlfile) on " + article +
                                   protocol + " listener. They apply to MQTT+SSL and MQTT+WSS only.");
        }
    }

    // certfile and keyfile are one pair: half a credential is a mistake that only surfaces at
    // run time, when the port that was configured for another certificate answers with none.
    if (hasCertfile != hasKeyfile)
    {
        throw invalid_argument("The configuration key '" + keyPrefix + "' sets " +
                               (hasCertfile ? "certfile" : "keyfile") + " without " +
                               (hasCertfile ? "keyfile" : "certfile") + ". A listener needs both its certificate "
                                             "and its private key, or neither.");
    }

    // verify_depth: the same integer the global ssl_keys.verify_depth is. Anything that is not a
    // non-negative integer - including a negative one - would be read as a verification depth and
    // silently trusted by OpenSSL's own conversion.
    if (!listener.m_verify_depth.isNull())
    {
        const auto text = listener.m_verify_depth.asString().trim();
        auto       isNumber = !text.empty();
        for (const auto character: text)
        {
            isNumber = isNumber && character >= '0' && character <= '9';
        }
        if (!isNumber)
        {
            throw invalid_argument("The configuration key '" + keyPrefix +
                                   ".verify_depth' should be a non-negative integer.");
        }
    }

    // The revocation automation overrides. Empty or absent means "use the global ssl_keys
    // value"; anything else must be a value the fetch path will actually attempt - an http(s)
    // URL for the responder fields, a URL or a file path for crl_url.
    if (!listener.m_ocsp_responder_url.isNull() &&
        !isValidHttpUrl(listener.m_ocsp_responder_url.asString()))
    {
        throw invalid_argument("The configuration key '" + keyPrefix +
                               ".ocsp_responder_url' should be an http:// or https:// URL.");
    }
    if (!listener.m_ocsp_url.isNull() && !isValidHttpUrl(listener.m_ocsp_url.asString()))
    {
        throw invalid_argument("The configuration key '" + keyPrefix +
                               ".ocsp_url' should be an http:// or https:// URL.");
    }
    if (!listener.m_crl_url.isNull() && !isValidCrlSource(listener.m_crl_url.asString()))
    {
        throw invalid_argument("The configuration key '" + keyPrefix +
                               ".crl_url' should be an http:// or https:// URL or a file path.");
    }

    // The revocation automation overrides only apply where TLS material applies: a plain listener
    // never offers TLS, so a responder URL or a CRL source there is ignored at run time and
    // nothing would tell the operator. Checked with the same words the per-listener TLS check
    // uses, so the mistake names the same field list whichever key carries it.
    const auto revocationProtocol = listener.m_protocol.asString().toUpperCase();
    if (revocationProtocol != "MQTT+SSL" && revocationProtocol != "MQTT+WSS")
    {
        const auto hasRevocationField = !listener.m_ocsp_responder_url.isNull() || !listener.m_ocsp_url.isNull() ||
                                        !listener.m_crl_url.isNull();
        if (hasRevocationField)
        {
            const auto article = !revocationProtocol.empty() &&
                                     std::string("AEIOU").find(revocationProtocol[0]) != std::string::npos
                                     ? "an "
                                     : "a ";
            throw invalid_argument("The configuration key '" + keyPrefix +
                                   "' sets revocation automation (ocsp_responder_url, ocsp_url or "
                                   "crl_url) on " + article + revocationProtocol +
                                   " listener. They apply to MQTT+SSL and MQTT+WSS only.");
        }
    }
}

void validateListenerAddress(const CListener& listener, const std::string& keyPrefix)
{
    const auto path = listener.m_path.asString();
    const auto hasPath = !path.empty();
    const auto hasPort = !listener.m_port.isNull();

    if (hasPath && hasPort)
    {
        throw invalid_argument("The configuration key '" + keyPrefix +
                               "' sets both port and path. A listener is either a TCP port or a "
                               "Unix-domain socket path, not both.");
    }
    if (!hasPath && !hasPort)
    {
        throw invalid_argument("The configuration key '" + keyPrefix +
                               "' sets neither port nor path. A listener needs one of them.");
    }

    // socket_domain selects the address family of the listener, and a listener with a path has no
    // IP address family to select one for: refuse the combination before the platform decides
    // whether the path itself could ever be honoured, so the refusal is the same on every host.
    // An empty value is the schema's "unset" and is allowed, as it is for a TCP listener.
    if (hasPath)
    {
        const auto domain = listener.m_socket_domain.isNull()
                                ? string()
                                : string(listener.m_socket_domain.asString());
        if (!domain.empty())
        {
            throw invalid_argument(listenerLabel(listener) + "configuration key '" + keyPrefix +
                                   ".socket_domain' is set on a Unix-domain socket listener. A "
                                   "Unix-domain socket has no address family; leave it empty.");
        }
    }

    if (!hasPath)
    {
        const auto domain = listener.m_socket_domain.isNull()
                                ? string()
                                : string(listener.m_socket_domain.asString());
        const auto bindIp = string(listener.m_bind_ip.asString());
        if (domain == "ipv6")
        {
            // Empty and the existing "0.0.0.0" default mean every address, which for this
            // listener is every IPv6 address. The bind_ip schema admits IPv4 and IPv6 literals;
            // a specific IPv4 address cannot be honoured on an IPv6 socket.
            if (!bindIp.empty() && bindIp != "0.0.0.0" && !isValidIpv6(bindIp))
            {
                throw invalid_argument(listenerLabel(listener) + "configuration key '" +
                                       keyPrefix + ".bind_ip': '" + bindIp +
                                       "' is not an IPv6 address for a listener with socket_domain "
                                       "\"ipv6\".");
            }
        }
        else if (domain == "ipv4" && !bindIp.empty() && !isValidIpv4(bindIp))
        {
            throw invalid_argument(listenerLabel(listener) + "configuration key '" +
                                   keyPrefix + ".bind_ip': '" + bindIp +
                                   "' is not an IPv4 address for a listener with socket_domain "
                                   "\"ipv4\".");
        }
        return;
    }

#ifdef _WIN32
    throw invalid_argument("The configuration key '" + keyPrefix +
                           ".path' is a Unix-domain socket path, which is not available on Windows.");
#else
    if (path.front() != '/')
    {
        throw invalid_argument("The configuration key '" + keyPrefix + ".path' should be an absolute path: '" +
                               path + "'.");
    }

    // The directory has to exist before the broker starts: bind() cannot create one, and a path
    // whose parent is missing fails at run time with an error about the path rather than the
    // directory. Refused here, where the message can name the missing directory.
    const auto directory = std::filesystem::path(path.c_str()).parent_path();
    std::error_code error;
    if (!std::filesystem::is_directory(directory, error))
    {
        throw invalid_argument("The configuration key '" + keyPrefix + ".path': directory '" +
                               directory.string() + "' does not exist or is not a directory. The "
                               "Unix-domain socket file is created there at start.");
    }

    if (path.size() >= sizeof(sockaddr_un::sun_path))
    {
        throw invalid_argument("The configuration key '" + keyPrefix + ".path' is too long: '" + path +
                               "' is " + to_string(path.size()) + " bytes, and a Unix-domain socket path "
                               "is at most " + to_string(sizeof(sockaddr_un::sun_path) - 1) + ".");
    }

    // An encrypted protocol on a Unix-domain listener would ask for a TLS (or WebSocket) connection
    // over a socket that carries neither: refuse the protocol itself, not only the files it would
    // have used.
    const auto protocol = listener.m_protocol.asString().toUpperCase();
    if (protocol == "MQTT+SSL" || protocol == "MQTT+WSS")
    {
        throw invalid_argument("The configuration key '" + keyPrefix +
                               "' sets protocol " + protocol +
                               " on a Unix-domain socket listener. TLS is not available on a "
                               "Unix-domain socket: use MQTT, and let access be decided by the "
                               "permissions on the socket file.");
    }

    // Settings that only a network socket can honour. Refused, not ignored: an operator who set
    // them expects them to apply, and a Unix socket both cannot present a certificate and has no
    // Internet address to judge or to learn from a PROXY header.
    if (!listener.m_certfile.isNull() || !listener.m_keyfile.isNull() || !listener.m_cafile.isNull() ||
        !listener.m_crlfile.isNull() || !listener.m_verify_depth.isNull())
    {
        throw invalid_argument("The configuration key '" + keyPrefix +
                               "' sets TLS material on a Unix-domain socket listener. TLS is not "
                               "available on a Unix-domain socket: access is decided by the "
                               "permissions on the socket file.");
    }
    if (!listener.m_proxy_protocol.isNull() &&
        listener.m_proxy_protocol.asString().toLowerCase() != "none")
    {
        throw invalid_argument("The configuration key '" + keyPrefix +
                               ".proxy_protocol' is set on a Unix-domain socket listener. The PROXY "
                               "protocol carries an Internet address, which a Unix-domain socket "
                               "does not have; use none or leave it out.");
    }
    if (!listener.m_whitelist.asString().empty())
    {
        throw invalid_argument("The configuration key '" + keyPrefix +
                               ".whitelist' is set on a Unix-domain socket listener. An IP allow list "
                               "cannot judge a Unix-domain connection; who may connect is decided by "
                               "the permissions on the socket file.");
    }
    if (!listener.m_bind_ip.asString().empty())
    {
        throw invalid_argument("The configuration key '" + keyPrefix +
                               ".bind_ip' is set on a Unix-domain socket listener. A Unix-domain "
                               "socket has no IP address to bind.");
    }
#endif
}

void validateListenersAreDistinct(const sptk::WSArray<CListener>& listeners)
{
    // The address each listener claims, and the one that claimed it first - by key and by name, so
    // the refusal can name both ends of the collision.
    struct Claim
    {
        std::string key;
        std::string name;
    };
    std::map<std::string, Claim> claims;

    size_t index = 0;
    for (const auto& listener: listeners)
    {
        const auto prefix = "connections.listener[" + to_string(index++) + "]";
        // A disabled listener opens nothing, so it takes no address and collides with none: a
        // configuration may keep a spare socket listener switched off beside a live one.
        if (!listener.m_enable.isNull() && !listener.m_enable.asBool())
        {
            continue;
        }

        const auto path = listener.m_path.asString();
        // A listener with neither a port nor a path opens nothing either - the start skips it -
        // so it claims no address. Port 0 is what a suite or a template uses for "no listener on
        // this protocol", and two of those are not a collision.
        if (path.empty() && listener.m_port.asInteger() <= 0)
        {
            continue;
        }

        std::string address;
        if (!path.empty())
        {
            address = "socket path '" + path + "'";
        }
        else
        {
            const auto domain = listener.m_socket_domain.isNull()
                                    ? string()
                                    : string(listener.m_socket_domain.asString());
            const auto configured = string(listener.m_bind_ip.asString());
            if (domain == "ipv6")
            {
                const auto bindIp = configured.empty() || configured == "0.0.0.0" ? "::" : configured;
                address = "address [" + bindIp + "]:" + to_string(listener.m_port.asInteger());
            }
            else
            {
                const auto bindIp = configured.empty() ? std::string("0.0.0.0") : configured;
                address = "address " + bindIp + ":" + to_string(listener.m_port.asInteger());
            }
        }

        const auto [claim, inserted] = claims.emplace(address, Claim {prefix, listener.m_name.asString()});
        if (!inserted)
        {
            throw invalid_argument("The configuration keys '" + claim->second.key + "' (listener '" +
                                   claim->second.name + "') and '" + prefix + "' (listener '" +
                                   listener.m_name.asString() + "') name the same " + address +
                                   ". One listener per address: the second one cannot open what the "
                                   "first already serves.");
        }
    }
}

} // namespace xmq

ListenerManager::ListenerManager(Settings* settings, const OnChangeEvent& onChange)
    : m_settings(settings)
    , m_onChange(onChange)
{
}

void ListenerManager::initialize(bool& changed)
{
    setMissingIds(m_settings->m_connections.m_listener, changed);
}

uint64_t ListenerManager::control(const string& action, const CListener& listener)
{
    if (action == "add" || action == "modify")
    {
        // Refused before anything is changed: an allow list that does not parse would otherwise
        // admit nobody, and a person editing it should be told while they can still see it.
        if (!IpWhitelist::isValid(listener.m_whitelist.asString()))
        {
            throw invalid_argument("The IP white list is not valid. Enter comma-separated IPv4 addresses, "
                                   "each with an optional /prefix, or leave it empty to allow anyone.");
        }
        if (!listener.m_proxy_protocol.isNull())
        {
            const auto proxyProtocol = listener.m_proxy_protocol.asString().toLowerCase();
            if (proxyProtocol != "none" && proxyProtocol != "v1" && proxyProtocol != "v2")
            {
                throw invalid_argument("The PROXY protocol is not valid. It is none, v1 or v2: "
                                       "none reads no header, v1 or v2 read one of each before the "
                                       "MQTT protocol starts.");
            }
        }
        validateListenerSecurityFields(listener, "listener");
        validateListenerTlsFields(listener, "listener");
        validateListenerAddress(listener, "listener");
    }

    auto&      listeners = m_settings->m_connections.m_listener;
    auto       id = listener.m_id.asInt64();
    const auto addressKey = listener.m_path.asString().empty()
                                ? "port " + to_string(listener.m_port.asInteger())
                                : "path " + listener.m_path.asString();
    // "listener" is what the validation messages above call an unnamed listener; the duplicate
    // messages below use the same shape as before but name a path where a port is not the address.
    auto       foundId = WSArray<CListener>::iterator {listeners.end()};
    auto       foundAddress = WSArray<CListener>::iterator {listeners.end()};
    for (auto iterator = listeners.begin(); iterator != listeners.end(); ++iterator)
    {
        if (iterator->m_id.asInt64() == id)
        {
            foundId = iterator;
        }
        const auto sameAddress = listener.m_path.asString().empty()
                                     ? (iterator->m_path.asString().empty() &&
                                        iterator->m_port.asInteger() == listener.m_port.asInteger())
                                     : iterator->m_path.asString() == listener.m_path.asString();
        if (sameAddress)
        {
            foundAddress = iterator;
        }
    }

    // A socket path this broker does not already serve must be free, and is checked before the
    // configuration is written: saving a listener that cannot bind would leave a node whose next
    // start fails on a path this very change chose. A listener that keeps its own path - a modify
    // that changes only its settings - owns the file already, and is not refused for it.
    if (const auto path = listener.m_path.asString(); !path.empty())
    {
        const auto owned = foundId != listeners.end() && foundId->m_path.asString() == path;
        if (!owned)
        {
            checkUnixSocketPathFree("Listener '" + listener.m_name.asString() + "'", path);
        }
    }

    if (action == "add")
    {
        CListener newListener(listener);
        newListener.m_id.setInt64(nextSerialId());
        if (foundId != listeners.end() || foundAddress != listeners.end())
        {
            throw invalid_argument("Listener already exists, or " + addressKey + " is used: " +
                                   listener.m_name.asString());
        }
        listeners.push_back(newListener);
        id = newListener.m_id.asInt64();
    }
    else if (action == "modify")
    {
        if (foundId == listeners.end())
        {
            throw invalid_argument("Listener doesn't exist: " + listener.m_name.asString());
        }

        if (foundAddress != listeners.end() && foundId != foundAddress)
        {
            throw invalid_argument(addressKey + " is used by another listener: " + foundAddress->m_name.asString());
        }
        *foundId = listener;
    }
    else if (action == "remove")
    {
        if (foundId == listeners.end())
        {
            throw invalid_argument("Listener doesn't exist: id=" + to_string(id));
        }
        listeners.erase(foundId);
    }
    else
    {
        throw invalid_argument("Invalid action: " + action);
    }

    m_onChange();

    return id;
}
