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

#include <chrono>

namespace xmq::test {

/// How much slower than a bare-metal Linux box the Windows farm machine is, for the timers and
/// thread scheduling the suite waits on: a cluster mesh that forms in 1.5 s there forms in 5 s
/// in the VirtualBox VM, and events that arrive in well under a 2 s wait there arrive in 5 s
/// here. The scale is applied where a timeout is consumed, so a test states the wait it needs
/// on a normal machine and every waitFor-style helper stretches it on Windows by the same
/// factor; non-Windows timing is exactly as written.
#ifdef _WIN32
inline constexpr int testTimeoutScale = 4;
#else
inline constexpr int testTimeoutScale = 1;
#endif

[[nodiscard]] inline std::chrono::milliseconds scaledTestTimeout(const std::chrono::milliseconds timeout)
{
    return timeout * testTimeoutScale;
}

} // namespace xmq::test
