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

using namespace std;
using namespace sptk;
using namespace xmq;

namespace xmq {

void validateListenerSecurityFields(const CListener& listener, const std::string& keyPrefix)
{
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
    }

    auto&      listeners = m_settings->m_connections.m_listener;
    auto       id = listener.m_id.asInt64();
    const auto port = listener.m_port.asInteger();
    auto       foundId = WSArray<CListener>::iterator {listeners.end()};
    auto       foundPort = WSArray<CListener>::iterator {listeners.end()};
    for (auto iterator = listeners.begin(); iterator != listeners.end(); ++iterator)
    {
        if (iterator->m_id.asInt64() == id)
        {
            foundId = iterator;
        }
        if (iterator->m_port.asInteger() == port)
        {
            foundPort = iterator;
        }
    }

    if (action == "add")
    {
        CListener newListener(listener);
        newListener.m_id.setInt64(nextSerialId());
        if (foundId != listeners.end() || foundPort != listeners.end())
        {
            throw invalid_argument("Listener already exists, or port is used: " + listener.m_name.asString());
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

        if (foundPort != listeners.end() && foundId != foundPort)
        {
            throw invalid_argument("Port is used by another listener: " + foundPort->m_name.asString());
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
