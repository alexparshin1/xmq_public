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

#include "VersionCompatibility.h"

#include <algorithm>
#include <charconv>
#include <cstdlib>

namespace xmq::cluster {

namespace {

bool takeNumber(std::string_view& text, int& value)
{
    const auto* begin = text.data();
    const auto* end = text.data() + text.size();
    const auto [pointer, error] = std::from_chars(begin, end, value);
    if (error != std::errc {} || pointer == begin || value < 0)
    {
        return false;
    }
    text.remove_prefix(static_cast<size_t>(pointer - begin));
    return true;
}

} // namespace

bool parseXmqVersion(const std::string_view text, XmqVersion& version)
{
    auto rest = text;
    if (rest.empty())
    {
        return false;
    }
    int major = 0;
    int minor = 0;
    int patch = 0;
    if (!takeNumber(rest, major) || rest.empty() || rest.front() != '.')
    {
        return false;
    }
    rest.remove_prefix(1);
    if (!takeNumber(rest, minor))
    {
        return false;
    }
    if (!rest.empty())
    {
        if (rest.front() != '.')
        {
            return false;
        }
        rest.remove_prefix(1);
        if (!takeNumber(rest, patch) || !rest.empty())
        {
            return false;
        }
    }
    version = {major, minor, patch};
    return true;
}

bool versionsCompatible(const std::string_view first, const std::string_view second)
{
    XmqVersion a;
    XmqVersion b;
    if (!parseXmqVersion(first, a) || !parseXmqVersion(second, b))
    {
        return false;
    }
    return a.major == b.major && std::abs(a.minor - b.minor) <= 1;
}

std::string compatibilityWindowDescription()
{
    return "same major version and at most one minor version apart (one-minor rolling-upgrade window)";
}

} // namespace xmq::cluster
