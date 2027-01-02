/**
 * Small platform-dependent pieces of xmq_runner.
 *
 * Kept in one place so the Linux, FreeBSD and Windows builds differ in the
 * implementation here and not in the screens or the run control flow.
 */
#pragma once

#include <ctime>
#include <filesystem>
#include <string>
#include <vector>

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

/// @brief Local time for @p time, filling @p parts; false when it cannot be converted.
///
/// localtime_r is POSIX; Windows spells the thread-safe call localtime_s.
bool localTime(std::time_t time, std::tm& parts);

/// @brief Name of the local Python interpreter: $XMQ_PYTHON when set, otherwise
///        python3 on POSIX and python on Windows.
std::string pythonExecutable();

/// @brief The command line as it should appear in the run log.
std::string describeCommand(const std::vector<std::string>& arguments);

struct ProcessResult
{
    int         exitCode {-1};
    std::string output;
};

/// @brief Run an executable with @p arguments directly, without a local shell, and capture stdout.
///
/// stderr and stdin are connected to the null device. On POSIX this is a fork/exec with a raw
/// pipe rather than popen/fdopen: FreeBSD's stdio FILE._file is a short, so popen() fails once
/// 50k connected clients hold descriptors above 32767. On Windows it is CreateProcessW with an
/// explicitly quoted command line.
ProcessResult captureProcess(const std::vector<std::string>& arguments);

/// @brief Run an executable with @p arguments directly, without a local shell.
///
/// stdin is always connected to the null device. stdout and stderr go to @p logFile when it is
/// non-empty (appended when @p appendToLog, truncated otherwise), to the null device when
/// @p discardOutput is true, and otherwise are inherited. Returns the process exit code, or -1
/// when it could not be started.
int runProcess(const std::vector<std::string>& arguments,
               const std::string& logFile = {},
               bool appendToLog = true,
               bool discardOutput = false);

/// @brief Network interfaces usable as client source-address NICs (carrier up, not loopback).
std::vector<std::string> networkInterfaces();

/// @brief IPv4 addresses configured on @p interfaceName.
std::vector<std::string> interfaceIPv4Addresses(const std::string& interfaceName);

} // namespace stand::platform
