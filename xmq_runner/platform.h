/**
 * Small platform-dependent pieces of xmq_runner.
 *
 * Kept in one place so the Linux, FreeBSD and Windows builds differ in the
 * implementation here and not in the screens or the run control flow.
 */
#pragma once

#include <filesystem>
#include <string>

namespace stand::platform {

/// Path to this executable, when the platform can tell without /proc mounts.
/// Empty when it cannot be determined.
std::filesystem::path executablePath();

/// The current account's home directory.
std::filesystem::path homeDirectory();

struct HostLoad
{
    double cpuPct {0};
    long   rssMb {0};
};

/// This host's CPU share and this process's resident memory. Consecutive calls
/// return the CPU use between them, matching what the status line shows.
HostLoad sampleHostLoad();

/// Remote shell script that prints four whitespace-separated values for the
/// broker process found by @p pgrepCommand: pid, CPU ticks, RSS in KiB and the
/// tick frequency. Linux reads /proc; FreeBSD (and other Unix hosts without
/// /proc) falls back to ps, expressing CPU time in microseconds with a
/// frequency of 1000000 so the caller's rate calculation is unchanged.
std::string remoteBrokerStatsScript(const std::string& pgrepCommand);

/// @brief Run @p command through the shell and return its standard output.
///
/// This uses a raw pipe and fork/exec instead of popen/fdopen: on FreeBSD, stdio's fdopen()
/// refuses a descriptor above 32767 (`EMFILE`), and an xmq_scn process with 50k connected
/// clients has all its free file descriptors above that. The broker watch and the sampler both
/// run while those descriptors are open, so popen() silently failed exactly in the middle of a
/// run and froze their figures.
std::string shellOutput(const std::string& command);

} // namespace stand::platform
