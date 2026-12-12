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

#include "ListenerKey.h"

#include <cstring>
#include <exception>
#include <string_view>

using namespace std;

namespace xmq {

namespace {

constexpr auto tcpPrefix = "tcp:";
constexpr auto unixPrefix = "unix:";

bool startsWith(const string& text, const string_view prefix)
{
    return text.size() >= prefix.size() && text.compare(0, prefix.size(), prefix) == 0;
}

} // namespace

string tcpListenerKey(const uint16_t port)
{
    return string(tcpPrefix) + to_string(port);
}

string unixListenerKey(const string& path)
{
    return string(unixPrefix) + path;
}

string listenerKeyName(const string& key)
{
    if (startsWith(key, unixPrefix))
    {
        return "socket " + key.substr(strlen(unixPrefix));
    }
    if (startsWith(key, tcpPrefix))
    {
        return "port " + key.substr(strlen(tcpPrefix));
    }
    return key;
}

uint16_t listenerKeyPort(const string& key)
{
    if (!startsWith(key, tcpPrefix))
    {
        return 0;
    }
    try
    {
        return static_cast<uint16_t>(stoul(key.substr(strlen(tcpPrefix))));
    }
    catch (const exception&)
    {
        return 0;
    }
}

} // namespace xmq
