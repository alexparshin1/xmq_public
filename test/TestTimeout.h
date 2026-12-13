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

#include <atomic>
#include <chrono>
#include <filesystem>
#include <string>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace xmq::test {

/// How much slower than a bare-metal Linux box the Windows farm machine is, for the timers and
/// thread scheduling the suite waits on: a cluster mesh that forms in 1.5 s there forms in 5 s
/// in the VirtualBox VM, and events that arrive in well under a 2 s wait there arrive in 5 s
/// here. The scale is applied where a timeout is consumed, so a test states the wait it needs
/// on a normal machine and every waitFor-style helper stretches it on Windows by the same
/// factor; non-Windows timing is exactly as written.
#ifdef _WIN32
inline constexpr int testTimeoutScale = 10;
#else
inline constexpr int testTimeoutScale = 1;
#endif

[[nodiscard]] inline std::chrono::milliseconds scaledTestTimeout(const std::chrono::milliseconds timeout)
{
    return timeout * testTimeoutScale;
}

/// A temp path that is unique per call, not per process. The pid-keyed names the suite used
/// to build shared one directory (or database file) across every test in a process, and on
/// Windows removing it while the previous test's database is still open in this process
/// throws - "being used by another process" - where the same removal is a no-op on Linux.
/// A counter makes the collision impossible; a leftover of a killed run is a different
/// name and is simply never touched again.
[[nodiscard]] inline std::filesystem::path uniqueTestPath(const std::string& prefix, const std::string& suffix = {})
{
    static std::atomic<unsigned long long> counter {0};
#ifdef _WIN32
    const auto pid = _getpid();
#else
    const auto pid = ::getpid();
#endif
    return std::filesystem::temp_directory_path() /
           (prefix + "_" + std::to_string(pid) + "_" + std::to_string(++counter) + suffix);
}

/// remove_all / remove that cannot fail a test: deleting a database file the same process
/// still holds open (or one a scanner has momentarily grabbed) is cleanup, not behaviour
/// under test, and on Windows both are ordinary.
inline void removeAllQuietly(const std::filesystem::path& path)
{
    std::error_code ignored;
    std::filesystem::remove_all(path, ignored);
}

inline void removeQuietly(const std::filesystem::path& path)
{
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
}

} // namespace xmq::test
