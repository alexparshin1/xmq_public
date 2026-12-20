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
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace xmq {

/// Values a fresh Linux host should carry for a broker serving high connection counts.
inline constexpr int64_t  TuneSomaxconn          = 32768;
inline constexpr int64_t  TuneTcpMaxSynBacklog   = 16384;
inline constexpr int64_t  TuneTcpTwReuse         = 1;
inline constexpr unsigned long long TuneSessionNofile = 2000000ULL;
inline constexpr unsigned long long TuneServiceNofile = 2097152ULL;
inline constexpr unsigned long long TuneRpsFlowEntries = 32768ULL;

/// Where xmq_tune reads the host, and where it writes its managed drop-ins. Tests point these at
/// a temporary tree; the defaults are the real Linux paths.
struct TunePaths
{
    std::filesystem::path              procSys {"/proc/sys"};
    std::filesystem::path              sysfsNet {"/sys/class/net"};
    std::filesystem::path              cpuOnline {"/sys/devices/system/cpu/online"};
    std::filesystem::path              sysctlDir {"/etc/sysctl.d"};
    std::filesystem::path              limitsFile {"/etc/security/limits.conf"};
    std::filesystem::path              limitsDir {"/etc/security/limits.d"};
    std::filesystem::path              udevDir {"/etc/udev/rules.d"};
    std::filesystem::path              systemdConfigDir {"/etc/systemd/system"};
    std::vector<std::filesystem::path> systemdUnitDirs {
        "/etc/systemd/system", "/usr/lib/systemd/system", "/lib/systemd/system", "/usr/local/lib/systemd/system"
    };
};

struct TuneOptions
{
    TunePaths                           paths;
    std::string                         interfaceName;       ///< Empty selects every physical single-queue interface.
    std::string                         userName;            ///< Login user whose hard nofile limit is checked.
    std::optional<unsigned long long>   sessionHardNofile;   ///< Current login session's hard RLIMIT_NOFILE.
};

enum class TuneStatus
{
    Ok,
    Drift,
    Skipped,
    Error
};

struct TuneItem
{
    TuneStatus  status {TuneStatus::Ok};
    std::string name;
    std::string current;
    std::string needed;
    std::string note;
};

struct TuneReport
{
    std::vector<TuneItem> items;

    [[nodiscard]] bool hasDrift() const noexcept;
    [[nodiscard]] bool hasErrors() const noexcept;
};

struct TuneApplyResult
{
    std::vector<std::string> changes; ///< Managed files written and runtime values set (or would be, for dry-run).
    std::vector<std::string> errors;
    bool                     needRelogin {false};
    bool                     needServiceReload {false};

    [[nodiscard]] bool ok() const noexcept
    {
        return errors.empty();
    }
};

/**
 * @brief Compare the host with the settings xmq_tune expects.
 */
[[nodiscard]] TuneReport checkTune(const TuneOptions& options);

/**
 * @brief Write managed drop-ins and apply runtime values. With @p dryRun nothing is changed.
 */
[[nodiscard]] TuneApplyResult applyTune(const TuneOptions& options, bool dryRun);

/**
 * @brief Render a check report as an aligned table.
 */
[[nodiscard]] std::string formatTuneReport(const TuneReport& report);

} // namespace xmq
