/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "OtlpEndpoint.h"

#include <sptk5/String.h>

#include <charconv>

using namespace std;
using namespace sptk;

namespace xmq {

optional<OtlpEndpoint> parseOtlpEndpoint(const string& endpoint, string& error)
{
    error.clear();

    if (endpoint.find('\0') != string::npos)
    {
        error = "must not contain NUL characters";
        return nullopt;
    }

    const String trimmed = String(endpoint).trim();
    const string text(trimmed.c_str(), trimmed.length());
    if (text.empty())
    {
        error = "must not be empty";
        return nullopt;
    }
    for (const auto character: text)
    {
        const auto byte = static_cast<unsigned char>(character);
        if (byte <= 0x20 || byte == 0x7F)
        {
            error = "must not contain whitespace or control characters";
            return nullopt;
        }
    }

    OtlpEndpoint result;
    size_t       prefixLength = 0;
    if (text.starts_with("https://"))
    {
        result.encrypted = true;
        prefixLength = 8;
    }
    else if (text.starts_with("http://"))
    {
        prefixLength = 7;
    }
    else
    {
        error = "must start with http:// or https://";
        return nullopt;
    }

    // Query and fragment are not part of the endpoint the exporter uses; the URL parser the
    // exporter used before ignored them too. Drop them before splitting the path.
    string target = text.substr(prefixLength);
    if (const auto fragment = target.find('#'); fragment != string::npos)
    {
        target.erase(fragment);
    }
    if (const auto query = target.find('?'); query != string::npos)
    {
        target.erase(query);
    }

    const auto   slash = target.find('/');
    const string authority = target.substr(0, slash);
    if (authority.empty())
    {
        error = "must name a host";
        return nullopt;
    }
    if (authority.find('@') != string::npos)
    {
        error = "must not contain credentials";
        return nullopt;
    }

    string host;
    string portText;
    bool   hasPort = false;

    if (authority.front() == '[')
    {
        const auto close = authority.find(']');
        if (close == string::npos || close == 1 || authority.substr(1, close - 1).find(':') == string::npos)
        {
            error = "has an invalid bracketed host";
            return nullopt;
        }
        host = authority.substr(1, close - 1);
        if (close + 1 < authority.size())
        {
            if (authority[close + 1] != ':')
            {
                error = "has an invalid port separator";
                return nullopt;
            }
            portText = authority.substr(close + 2);
            hasPort = true;
        }
    }
    else
    {
        const auto colon = authority.find(':');
        if (colon != string::npos)
        {
            if (authority.find(':', colon + 1) != string::npos)
            {
                error = "must enclose an IPv6 host in brackets";
                return nullopt;
            }
            host = authority.substr(0, colon);
            portText = authority.substr(colon + 1);
            hasPort = true;
        }
        else
        {
            host = authority;
        }
    }

    if (host.empty())
    {
        error = "must name a host";
        return nullopt;
    }
    if (host.find_first_of("[]@/?#\\") != string::npos)
    {
        error = "has an invalid host";
        return nullopt;
    }

    if (hasPort)
    {
        unsigned int parsedPort = 0;
        const auto   parsed = from_chars(portText.data(), portText.data() + portText.size(), parsedPort);
        if (portText.empty() || parsed.ec != errc {} || parsed.ptr != portText.data() + portText.size() ||
            parsedPort == 0 || parsedPort > 65535)
        {
            error = "names a port outside 1..65535";
            return nullopt;
        }
        result.port = static_cast<uint16_t>(parsedPort);
    }
    result.host = std::move(host);

    if (slash != string::npos)
    {
        result.basePath = target.substr(slash);
        const auto last = result.basePath.find_last_not_of('/');
        if (last == string::npos)
        {
            result.basePath.clear();
        }
        else
        {
            result.basePath.erase(last + 1);
        }
    }

    return result;
}

} // namespace xmq
