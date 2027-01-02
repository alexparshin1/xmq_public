#include "platform.h"

#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <fstream>

#ifndef _WIN32
#include <fcntl.h>
#include <pwd.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#if defined(__FreeBSD__)
#include <sys/resource.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <sys/user.h>
#endif

using namespace std;

namespace stand::platform {

filesystem::path executablePath()
{
#if defined(__linux__)
    error_code error;
    const auto path = filesystem::read_symlink("/proc/self/exe", error);
    if (!error && !path.empty())
    {
        return path;
    }
#elif defined(__FreeBSD__)
    int    mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PATHNAME, -1};
    char   path[PATH_MAX] {};
    size_t length = sizeof(path);
    if (sysctl(mib, 4, path, &length, nullptr, 0) == 0 && length > 0)
    {
        return filesystem::path(path);
    }
#endif
    return {};
}

filesystem::path homeDirectory()
{
#ifndef _WIN32
    if (const char* home = getenv("HOME"); home != nullptr && *home != '\0')
    {
        return filesystem::path(home);
    }
    if (const passwd* entry = getpwuid(getuid()); entry != nullptr && entry->pw_dir != nullptr && *entry->pw_dir != '\0')
    {
        return filesystem::path(entry->pw_dir);
    }
#endif
    return {};
}

HostLoad sampleHostLoad()
{
    static unsigned long long lastBusy = 0;
    static unsigned long long lastTotal = 0;

    HostLoad load;
#if defined(__FreeBSD__)
    long cpTime[CPUSTATES] = {};
    size_t length = sizeof(cpTime);
    if (sysctlbyname("kern.cp_time", &cpTime, &length, nullptr, 0) == 0)
    {
        unsigned long long total = 0;
        for (const auto value: cpTime)
        {
            total += static_cast<unsigned long long>(value);
        }
        const auto idle = static_cast<unsigned long long>(cpTime[CP_IDLE]);
        const auto busy = total > idle ? total - idle : 0;
        if (lastTotal && total > lastTotal)
        {
            load.cpuPct = 100.0 * static_cast<double>(busy - lastBusy) / static_cast<double>(total - lastTotal);
        }
        lastBusy = busy;
        lastTotal = total;
    }

    const int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, getpid()};
    kinfo_proc process {};
    size_t     processLength = sizeof(process);
    if (sysctl(mib, 4, &process, &processLength, nullptr, 0) == 0 && processLength > 0)
    {
        const auto pageSize = sysconf(_SC_PAGESIZE);
        if (pageSize > 0)
        {
            load.rssMb = static_cast<long>(static_cast<unsigned long long>(process.ki_rssize) *
                                           static_cast<unsigned long long>(pageSize) / (1024ULL * 1024ULL));
        }
    }
#else
    if (ifstream stat("/proc/stat"); stat)
    {
        string cpu;
        unsigned long long fields[10] {};
        stat >> cpu;
        for (auto& value: fields)
        {
            stat >> value;
        }
        const auto total = fields[0] + fields[1] + fields[2] + fields[3] + fields[4] + fields[5] + fields[6] + fields[7];
        const auto busy = total - fields[3] - fields[4];
        if (lastTotal && total > lastTotal)
        {
            load.cpuPct = 100.0 * static_cast<double>(busy - lastBusy) / static_cast<double>(total - lastTotal);
        }
        lastBusy = busy;
        lastTotal = total;
    }
    if (ifstream status("/proc/self/status"); status)
    {
        string line;
        while (getline(status, line))
        {
            if (line.starts_with("VmRSS:"))
            {
                load.rssMb = stol(line.substr(6)) / 1024;
                break;
            }
        }
    }
#endif
    return load;
}

string remoteBrokerStatsScript(const string& pgrepCommand)
{
    // The Linux branch keeps the /proc reading: CPU is differenced between samples instead of
    // asking ps for a lifetime average. FreeBSD has no /proc (and its procfs is optional), so the
    // other branch reports ps CPU time converted to microseconds and the same four-field layout.
    return "pid=$(" + pgrepCommand + " | head -1); [ -n \"$pid\" ] || exit 0; "
           "if [ -r \"/proc/$pid/stat\" ] && [ -r \"/proc/$pid/status\" ]; then "
           "echo $pid; "
           "awk \"{print \\$14 + \\$15}\" /proc/$pid/stat; "
           "awk \"/VmRSS/{print \\$2}\" /proc/$pid/status; "
           "getconf CLK_TCK; "
           "else "
           "echo $pid; "
           "ps -o time= -p $pid | awk -F: '{ if (NF==3) printf \"%.0f\\n\", ($1*3600+$2*60+$3)*1000000; "
           "else if (NF==2) printf \"%.0f\\n\", ($1*60+$2)*1000000; else printf \"%.0f\\n\", $1*1000000 }'; "
           "ps -o rss= -p $pid; "
           "echo 1000000; "
           "fi";
}

string shellOutput(const string& command)
{
#if defined(_WIN32)
    string output;
    if (FILE* pipe = _popen(command.c_str(), "r"); pipe != nullptr)
    {
        char buffer[4096];
        while (fgets(buffer, sizeof(buffer), pipe) != nullptr)
        {
            output += buffer;
        }
        _pclose(pipe);
    }
    return output;
#else
    int pipeFds[2] = {-1, -1};
    if (pipe(pipeFds) != 0)
    {
        return {};
    }
    const pid_t pid = fork();
    if (pid < 0)
    {
        close(pipeFds[0]);
        close(pipeFds[1]);
        return {};
    }
    if (pid == 0)
    {
        close(pipeFds[0]);
        if (dup2(pipeFds[1], STDOUT_FILENO) < 0)
        {
            _exit(127);
        }
        if (pipeFds[1] != STDOUT_FILENO)
        {
            close(pipeFds[1]);
        }
        if (const int devNull = open("/dev/null", O_RDONLY); devNull >= 0)
        {
            if (devNull != STDIN_FILENO)
            {
                dup2(devNull, STDIN_FILENO);
                close(devNull);
            }
        }
        execl("/bin/sh", "sh", "-c", command.c_str(), static_cast<char*>(nullptr));
        _exit(127);
    }

    close(pipeFds[1]);
    string output;
    char   buffer[4096];
    for (;;)
    {
        const auto count = read(pipeFds[0], buffer, sizeof(buffer));
        if (count > 0)
        {
            output.append(buffer, static_cast<size_t>(count));
            continue;
        }
        if (count < 0 && errno == EINTR)
        {
            continue;
        }
        break;
    }
    close(pipeFds[0]);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
    {
    }
    return output;
#endif
}

} // namespace stand::platform
