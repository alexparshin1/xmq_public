/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "ListenerPort.h"

#include <cerrno>
#include <format>
#include <sptk5/Exception.h>
#include <sptk5/net/TCPSocket.h>

#include <ctime>

#ifndef _WIN32
#include <pwd.h>
#include <sys/stat.h>
#include <sys/types.h>
#endif

using namespace std;
using namespace sptk;

namespace xmq {

bool isListenerPortAvailable(const std::string& bindAddress, const std::uint16_t port, const bool ipv6)
{
    if (port == 0)
    {
        // Any port: nothing to be unavailable about.
        return true;
    }

    if (ipv6)
    {
        sockaddr_in6 address {};
        address.sin6_family = AF_INET6;
        address.sin6_port = htons(port);
        if (bindAddress.empty() || bindAddress == "0.0.0.0")
        {
            address.sin6_addr = in6addr_any;
        }
        else if (inet_pton(AF_INET6, bindAddress.c_str(), &address.sin6_addr) != 1)
        {
            // A malformed or non-IPv6 literal is left to addIpv6Listener(), which reports it.
            return true;
        }
#ifdef _WIN32
        const auto socketHandle = ::socket(AF_INET6, SOCK_STREAM, IPPROTO_TCP);
        if (socketHandle == INVALID_SOCKET)
        {
            return true;
        }
        const int one = 1;
        ::setsockopt(socketHandle, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char*>(&one), sizeof(one));
        const BOOL exclusive = TRUE;
        ::setsockopt(socketHandle, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                     reinterpret_cast<const char*>(&exclusive), sizeof(exclusive));
        const auto result = ::bind(socketHandle, reinterpret_cast<sockaddr*>(&address), sizeof(address));
        const auto error = result == 0 ? 0 : ::WSAGetLastError();
        ::closesocket(socketHandle);
        return error != WSAEADDRINUSE;
#else
        const auto socketHandle = ::socket(AF_INET6, SOCK_STREAM, 0);
        if (socketHandle < 0)
        {
            return true;
        }
        int reuse = 1;
        ::setsockopt(socketHandle, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
        const int one = 1;
        ::setsockopt(socketHandle, IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof(one));
        const auto result = ::bind(socketHandle, reinterpret_cast<sockaddr*>(&address), sizeof(address));
        const auto error = result == 0 ? 0 : errno;
        ::close(socketHandle);
        return error != EADDRINUSE;
#endif
    }

    sockaddr_in address {};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    if (bindAddress.empty())
    {
        address.sin_addr.s_addr = htonl(INADDR_ANY);
    }
    else
    {
        address.sin_addr.s_addr = inet_addr(bindAddress.c_str());
        // A name or an address this probe cannot parse is left to addListener(), which resolves
        // and reports it. Answering "in use" here would name the wrong problem.
        if (address.sin_addr.s_addr == INADDR_NONE && bindAddress != "255.255.255.255")
        {
            return true;
        }
    }

    // A bind probe, not a connect probe: it asks the kernel the same question addListener() is
    // about to ask, on the configured address, and it does not need a listener that already
    // accepts connections to answer. SO_REUSEPORT is deliberately absent - the broker's own
    // listeners set it, and it is exactly what lets a second broker bind the same port.
#ifdef _WIN32
    const auto socketHandle = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (socketHandle == INVALID_SOCKET)
    {
        return true;
    }

    // Windows has no SO_REUSEPORT: there SO_REUSEADDR is what lets sockets share a port. The
    // probe must therefore ask for exclusive use, so a listener already bound with SO_REUSEADDR
    // still makes this fail.
    const BOOL exclusive = TRUE;
    ::setsockopt(socketHandle, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                 reinterpret_cast<const char*>(&exclusive), sizeof(exclusive));

    const auto result = ::bind(socketHandle, reinterpret_cast<sockaddr*>(&address), sizeof(address));
    const auto error = result == 0 ? 0 : ::WSAGetLastError();
    ::closesocket(socketHandle);
    return error != WSAEADDRINUSE;
#else
    const auto socketHandle = ::socket(AF_INET, SOCK_STREAM, 0);
    if (socketHandle < 0)
    {
        return true;
    }

    // SO_REUSEADDR, not SO_REUSEPORT: it lets the probe bind over a socket lingering in
    // TIME_WAIT, as the broker's own listeners are allowed to, without letting it share a port
    // with a live listener.
    int reuse = 1;
    ::setsockopt(socketHandle, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    const auto result = ::bind(socketHandle, reinterpret_cast<sockaddr*>(&address), sizeof(address));
    const auto error = result == 0 ? 0 : errno;
    ::close(socketHandle);
    return error != EADDRINUSE;
#endif
}

void checkListenerPortAvailable(const std::string& listener, const std::string& bindAddress,
                                const std::uint16_t port, const bool ipv6)
{
    if (isListenerPortAvailable(bindAddress, port, ipv6))
    {
        return;
    }

    const auto address = bindAddress.empty() ? (ipv6 ? "::" : "0.0.0.0") : bindAddress;
    const auto text = ipv6 ? "[" + string(address) + "]" : string(address);
    throw Exception(format("{} cannot listen on {}:{}: the port is already in use by another process.",
                           listener, text, port));
}

void checkUnixSocketPathFree(const std::string& listener, const std::string& path)
{
#ifndef _WIN32
    // lstat, not stat: a symlink at the path is itself the obstacle bind() will refuse, and the
    // link's own owner and time are what an operator has to look at.
    struct stat status = {};
    if (::lstat(path.c_str(), &status) != 0)
    {
        if (errno == ENOENT)
        {
            return;
        }
        throw Exception(format("{} cannot listen on socket {}: the path cannot be inspected; {}.",
                               listener, path, strerror(errno)));
    }

    // The owner is what an operator acts on: the socket is removed by its owner, or by root, and
    // knowing whose it is answers whether this broker started it. A uid with no name is still
    // worth printing - the number is what chown takes. getpwuid() and localtime() return a shared
    // static buffer, and this runs on whichever thread starts the server - the control API's, not
    // only main's - so the re-entrant forms are the ones that can be called here.
    string owner = format("uid {}", static_cast<unsigned long>(status.st_uid));
    {
        char          buffer[1024] = {};
        struct passwd account = {};
        struct passwd* found = nullptr;
        if (::getpwuid_r(status.st_uid, &account, buffer, sizeof(buffer), &found) == 0 &&
            found && found->pw_name)
        {
            owner += format(" ({})", found->pw_name);
        }
    }

    char      modified[32] = {};
    struct tm broken = {};
    if (::localtime_r(&status.st_mtime, &broken))
    {
        ::strftime(modified, sizeof(modified), "%Y-%m-%dT%H:%M:%S", &broken);
    }

    throw Exception(format("{} cannot listen on socket {}: the socket file already exists, owned by {}, "
                           "last modified {}. It may belong to a running broker; remove it yourself "
                           "if no broker is listening on it. The file is not removed automatically.",
                           listener, path, owner, modified[0] != '\0' ? modified : "at an unknown time"));
#else
    (void) listener;
    (void) path;
#endif
}

} // namespace xmq
