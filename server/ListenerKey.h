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

#pragma once

#include <cstdint>
#include <string>

namespace xmq {

/**
 * @brief The identity of the listener a connection arrived on.
 *
 * A TCP listener is known by its port, a Unix-domain listener by the path of its socket file, and
 * the broker keeps several per-listener policies - TLS material, the IP allow list, the PROXY
 * protocol mode, the security policy and the live connection count. One key has to name both
 * kinds, so it is a short string: "tcp:1883" or "unix:/run/xmq/xmq.sock". An empty key is a
 * connection that came from no listener at all (a unit-test socket); it resolves to the global
 * policy, which is how the broker behaved before per-listener settings existed.
 *
 * The port is still what a TCP listener binds and what the configuration shows; only the internal
 * identity of a listener is the key, and it is never shown to a user as is: listenerKeyName()
 * words it for log lines and refusals.
 */
std::string tcpListenerKey(std::uint16_t port);

/**
 * @brief The key of a Unix-domain listener.
 * @param path              Absolute path of the socket file.
 */
std::string unixListenerKey(const std::string& path);

/**
 * @brief A listener key worded for a log line: "port 1883" or "socket /run/xmq/xmq.sock".
 *
 * The empty key has no name of its own; callers that can see it word it themselves.
 */
std::string listenerKeyName(const std::string& key);

/**
 * @brief The port of a TCP listener key, or 0 for a Unix key and for the empty key.
 */
std::uint16_t listenerKeyPort(const std::string& key);

} // namespace xmq
