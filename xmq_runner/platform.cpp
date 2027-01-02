#include "platform.h"

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <set>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <psapi.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <pwd.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#if defined(__FreeBSD__)
#include <net/if_types.h>
#include <sys/resource.h>
#include <sys/sysctl.h>
#include <sys/user.h>
#endif
#endif

using namespace std;

namespace stand::platform {

namespace {

#if defined(_WIN32)
wstring utf8ToWide(const string& text)
{
    if (text.empty())
    {
        return {};
    }
    const auto length = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (length <= 0)
    {
        return {};
    }
    wstring result(static_cast<size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(), length);
    return result;
}

string wideToUtf8(const wstring& text)
{
    if (text.empty())
    {
        return {};
    }
    const auto length = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (length <= 0)
    {
        return {};
    }
    string result(static_cast<size_t>(length), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(), length, nullptr, nullptr);
    return result;
}

void ensureWinsock()
{
    static const int started = [] { WSADATA data {}; return WSAStartup(MAKEWORD(2, 2), &data) == 0 ? 1 : 0; }();
    (void) started;
}

wstring quoteWindowsArgument(const wstring& argument)
{
    if (argument.empty())
    {
        return L"\"\"";
    }
    bool needsQuotes = false;
    for (const auto character: argument)
    {
        if (character == L' ' || character == L'\t' || character == L'"')
        {
            needsQuotes = true;
            break;
        }
    }
    if (!needsQuotes)
    {
        return argument;
    }
    wstring quoted {L"\""};
    size_t  backslashes = 0;
    for (const auto character: argument)
    {
        if (character == L'\\')
        {
            ++backslashes;
            continue;
        }
        if (character == L'"')
        {
            quoted.append(backslashes * 2 + 1, L'\\');
            quoted.push_back(L'"');
            backslashes = 0;
            continue;
        }
        if (backslashes > 0)
        {
            quoted.append(backslashes, L'\\');
            backslashes = 0;
        }
        quoted.push_back(character);
    }
    quoted.append(backslashes * 2, L'\\');
    quoted.push_back(L'"');
    return quoted;
}

wstring buildWindowsCommandLine(const vector<string>& arguments)
{
    wstring commandLine;
    for (size_t index = 0; index < arguments.size(); ++index)
    {
        if (index > 0)
        {
            commandLine.push_back(L' ');
        }
        commandLine += quoteWindowsArgument(utf8ToWide(arguments[index]));
    }
    return commandLine;
}

HANDLE openInheritable(const wchar_t* path, const DWORD access, const DWORD creation, const DWORD attributes = FILE_ATTRIBUTE_NORMAL)
{
    SECURITY_ATTRIBUTES security {sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    return CreateFileW(path, access, FILE_SHARE_READ | FILE_SHARE_WRITE, &security, creation, attributes, nullptr);
}

HANDLE duplicateInheritable(const HANDLE handle)
{
    if (handle == nullptr || handle == INVALID_HANDLE_VALUE)
    {
        return nullptr;
    }
    HANDLE duplicate = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), handle, GetCurrentProcess(), &duplicate, 0, TRUE, DUPLICATE_SAME_ACCESS))
    {
        return nullptr;
    }
    return duplicate;
}

int waitForProcess(HANDLE process)
{
    if (process == nullptr)
    {
        return -1;
    }
    WaitForSingleObject(process, INFINITE);
    DWORD exitCode = static_cast<DWORD>(-1);
    GetExitCodeProcess(process, &exitCode);
    CloseHandle(process);
    return static_cast<int>(exitCode);
}

struct WinChild
{
    HANDLE process {nullptr};
};

WinChild createWindowsChild(const vector<string>& arguments, HANDLE input, HANDLE output, HANDLE error)
{
    WinChild child;
    if (arguments.empty())
    {
        return child;
    }
    auto commandLine = buildWindowsCommandLine(arguments);
    vector<wchar_t> command(commandLine.begin(), commandLine.end());
    command.push_back(L'\0');

    // Pass only the three standard handles rather than every inheritable handle in xmq_runner:
    // an inherited extra handle made Windows OpenSSH hang before it executed the remote command.
    vector<HANDLE> inherited {input};
    if (output != input)
    {
        inherited.push_back(output);
    }
    if (error != input && error != output)
    {
        inherited.push_back(error);
    }
    SIZE_T attributeSize = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attributeSize);
    vector<BYTE> attributeStorage(attributeSize);
    auto* attributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributeStorage.data());
    bool attributesReady = attributeSize > 0 && InitializeProcThreadAttributeList(attributeList, 1, 0, &attributeSize);
    if (attributesReady)
    {
        attributesReady = UpdateProcThreadAttribute(attributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                                    inherited.data(), inherited.size() * sizeof(HANDLE),
                                                    nullptr, nullptr) != 0;
    }

    STARTUPINFOEXW startup {};
    startup.StartupInfo.cb = sizeof(startup);
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdInput = input;
    startup.StartupInfo.hStdOutput = output;
    startup.StartupInfo.hStdError = error;
    startup.lpAttributeList = attributesReady ? attributeList : nullptr;

    // CreateProcessW with a null application name does not resolve a bare program name like "ssh"
    // through PATH reliably on this SDK; SearchPathW finds the .exe once and CreateProcess gets it
    // as lpApplicationName.
    wstring applicationName = utf8ToWide(arguments[0]);
    wchar_t resolved[MAX_PATH] {};
    if (SearchPathW(nullptr, applicationName.c_str(), L".exe", static_cast<DWORD>(size(resolved)), resolved, nullptr) != 0)
    {
        applicationName = resolved;
    }

    PROCESS_INFORMATION info {};
    const DWORD creationFlags = CREATE_NO_WINDOW | (attributesReady ? EXTENDED_STARTUPINFO_PRESENT : 0);
    if (CreateProcessW(applicationName.c_str(), command.data(), nullptr, nullptr, TRUE, creationFlags, nullptr, nullptr,
                       &startup.StartupInfo, &info))
    {
        CloseHandle(info.hThread);
        child.process = info.hProcess;
    }
    if (attributeList != nullptr && attributeSize > 0)
    {
        DeleteProcThreadAttributeList(attributeList);
    }
    return child;
}

vector<pair<string, string>> windowsAddresses()
{
    ensureWinsock();
    vector<pair<string, string>> result;
    ULONG size = 0;
    const auto flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    ULONG status = GetAdaptersAddresses(AF_INET, flags, nullptr, nullptr, &size);
    if (status != ERROR_BUFFER_OVERFLOW || size == 0)
    {
        return result;
    }
    vector<BYTE> buffer(size);
    auto* adapters = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data());
    status = GetAdaptersAddresses(AF_INET, flags, nullptr, adapters, &size);
    if (status != NO_ERROR)
    {
        return result;
    }
    for (auto* adapter = adapters; adapter != nullptr; adapter = adapter->Next)
    {
        const auto interfaceName = wideToUtf8(adapter->FriendlyName ? adapter->FriendlyName : L"");
        for (auto* unicast = adapter->FirstUnicastAddress; unicast != nullptr; unicast = unicast->Next)
        {
            const auto* address = unicast->Address.lpSockaddr;
            if (address == nullptr || address->sa_family != AF_INET)
            {
                continue;
            }
            char text[INET_ADDRSTRLEN] {};
            const auto* in = reinterpret_cast<const sockaddr_in*>(address);
            if (InetNtopA(AF_INET, const_cast<IN_ADDR*>(&in->sin_addr), text, sizeof(text)) != nullptr)
            {
                result.emplace_back(interfaceName, text);
            }
        }
    }
    return result;
}
#else
string readSmallFile(const string& path)
{
    ifstream in(path);
    string   text;
    if (in.is_open())
    {
        getline(in, text);
    }
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' '))
    {
        text.pop_back();
    }
    return text;
}

bool linuxEthernet(const string& nic)
{
    if (nic == "lo")
    {
        return false;
    }
    static const char* const others[] {"docker", "virbr", "veth", "br-", "tun", "tap", "wl", "vir"};
    for (const auto* prefix: others)
    {
        if (nic.starts_with(prefix))
        {
            return false;
        }
    }
    return readSmallFile("/sys/class/net/" + nic + "/type") == "1";
}

bool linuxHasCarrier(const string& nic)
{
    return readSmallFile("/sys/class/net/" + nic + "/carrier") == "1";
}

#if !defined(__linux__)
bool nonEthernetName(const string& nic)
{
    if (nic == "lo" || nic == "lo0")
    {
        return true;
    }
    static const char* const others[] {"docker", "virbr", "veth", "br-", "tun", "tap", "wl", "vir", "bridge", "lagg",
                                       "pflog", "pfsync", "enc", "gif", "gre", "stf", "wg"};
    for (const auto* prefix: others)
    {
        if (nic.starts_with(prefix))
        {
            return true;
        }
    }
    return false;
}
#endif

void runChild(const vector<char*>& arguments, const int inFd, const int outFd, const int errFd)
{
    if (inFd >= 0 && inFd != STDIN_FILENO)
    {
        dup2(inFd, STDIN_FILENO);
    }
    if (outFd >= 0 && outFd != STDOUT_FILENO)
    {
        dup2(outFd, STDOUT_FILENO);
    }
    if (errFd >= 0 && errFd != STDERR_FILENO)
    {
        dup2(errFd, STDERR_FILENO);
    }
    if (inFd > STDERR_FILENO)
    {
        close(inFd);
    }
    if (outFd > STDERR_FILENO && outFd != inFd)
    {
        close(outFd);
    }
    if (errFd > STDERR_FILENO && errFd != inFd && errFd != outFd)
    {
        close(errFd);
    }
#if defined(__FreeBSD__)
    closefrom(3);
#endif
    execvp(arguments[0], arguments.data());
    _exit(127);
}

int waitExitCode(const pid_t pid)
{
    int status = 0;
    while (waitpid(pid, &status, 0) < 0)
    {
        if (errno != EINTR)
        {
            return -1;
        }
    }
    if (WIFEXITED(status))
    {
        return WEXITSTATUS(status);
    }
    if (WIFSIGNALED(status))
    {
        return 128 + WTERMSIG(status);
    }
    return -1;
}
#endif

} // namespace

filesystem::path executablePath()
{
#if defined(_WIN32)
    wstring buffer(MAX_PATH, L'\0');
    for (;;)
    {
        const auto length = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
        if (length == 0)
        {
            return {};
        }
        if (length < buffer.size())
        {
            buffer.resize(length);
            return filesystem::path(buffer);
        }
        buffer.resize(buffer.size() * 2);
    }
#elif defined(__linux__)
    error_code error;
    const auto path = filesystem::read_symlink("/proc/self/exe", error);
    if (!error && !path.empty())
    {
        return path;
    }
    return {};
#elif defined(__FreeBSD__)
    int    mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PATHNAME, -1};
    char   path[PATH_MAX] {};
    size_t length = sizeof(path);
    if (sysctl(mib, 4, path, &length, nullptr, 0) == 0 && length > 0)
    {
        return filesystem::path(path);
    }
    return {};
#else
    return {};
#endif
}

filesystem::path homeDirectory()
{
#if defined(_WIN32)
    wchar_t buffer[MAX_PATH * 4] {};
    const auto length = GetEnvironmentVariableW(L"USERPROFILE", buffer, static_cast<DWORD>(size(buffer)));
    if (length > 0 && length < size(buffer))
    {
        return filesystem::path(wstring(buffer, length));
    }
    wstring home;
    const auto driveLength = GetEnvironmentVariableW(L"HOMEDRIVE", buffer, static_cast<DWORD>(size(buffer)));
    if (driveLength > 0 && driveLength < size(buffer))
    {
        home.assign(buffer, driveLength);
        const auto pathLength = GetEnvironmentVariableW(L"HOMEPATH", buffer, static_cast<DWORD>(size(buffer)));
        if (pathLength > 0 && pathLength < size(buffer))
        {
            home.append(buffer, pathLength);
            return filesystem::path(home);
        }
    }
    return {};
#else
    if (const char* home = getenv("HOME"); home != nullptr && *home != '\0')
    {
        return filesystem::path(home);
    }
    if (const passwd* entry = getpwuid(getuid()); entry != nullptr && entry->pw_dir != nullptr && *entry->pw_dir != '\0')
    {
        return filesystem::path(entry->pw_dir);
    }
    return {};
#endif
}

HostLoad sampleHostLoad()
{
    static unsigned long long lastBusy = 0;
    static unsigned long long lastTotal = 0;

    HostLoad load;
#if defined(_WIN32)
    FILETIME idleTime {}, kernelTime {}, userTime {};
    if (GetSystemTimes(&idleTime, &kernelTime, &userTime))
    {
        const auto toU64 = [](const FILETIME& time)
        {
            return (static_cast<unsigned long long>(time.dwHighDateTime) << 32) | time.dwLowDateTime;
        };
        const auto idle = toU64(idleTime);
        const auto total = toU64(kernelTime) + toU64(userTime);
        const auto busy = total > idle ? total - idle : 0;
        if (lastTotal && total > lastTotal)
        {
            load.cpuPct = 100.0 * static_cast<double>(busy - lastBusy) / static_cast<double>(total - lastTotal);
        }
        lastBusy = busy;
        lastTotal = total;
    }
    PROCESS_MEMORY_COUNTERS_EX counters {};
    counters.cb = sizeof(counters);
    if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters), sizeof(counters)))
    {
        load.rssMb = static_cast<long>(counters.WorkingSetSize / (1024ULL * 1024ULL));
    }
#elif defined(__FreeBSD__)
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

bool localTime(const time_t time, tm& parts)
{
#if defined(_WIN32)
    return localtime_s(&parts, &time) == 0;
#else
    return localtime_r(&time, &parts) != nullptr;
#endif
}

string pythonExecutable()
{
    if (const char* configured = getenv("XMQ_PYTHON"); configured != nullptr && *configured != '\0')
    {
        return configured;
    }
#if defined(_WIN32)
    return "python";
#else
    return "python3";
#endif
}

string describeCommand(const vector<string>& arguments)
{
    string line;
    for (size_t index = 0; index < arguments.size(); ++index)
    {
        if (index > 0)
        {
            line += ' ';
        }
        const auto& argument = arguments[index];
        if (argument.empty() || argument.find_first_of(" \t") != string::npos)
        {
            line += '"' + argument + '"';
        }
        else
        {
            line += argument;
        }
    }
    return line;
}

ProcessResult captureProcess(const vector<string>& arguments)
{
    ProcessResult result;
    if (arguments.empty())
    {
        return result;
    }
#if defined(_WIN32)
    // Windows OpenSSH hangs when its stdout is an anonymous pipe (observed with ssh 9.5 from
    // CreateProcess): redirect to a temporary file instead, wait, then read the file.
    wchar_t tempPath[MAX_PATH] {};
    if (GetTempPathW(static_cast<DWORD>(size(tempPath)), tempPath) == 0)
    {
        return result;
    }
    wchar_t tempFile[MAX_PATH] {};
    if (GetTempFileNameW(tempPath, L"xmq", 0, tempFile) == 0)
    {
        return result;
    }
    HANDLE fileHandle = openInheritable(tempFile, GENERIC_WRITE | GENERIC_READ, TRUNCATE_EXISTING);
    HANDLE nullHandle = openInheritable(L"\\\\.\\NUL", GENERIC_READ | GENERIC_WRITE, OPEN_EXISTING);
    if (fileHandle == INVALID_HANDLE_VALUE || nullHandle == INVALID_HANDLE_VALUE)
    {
        if (fileHandle != INVALID_HANDLE_VALUE) CloseHandle(fileHandle);
        if (nullHandle != INVALID_HANDLE_VALUE) CloseHandle(nullHandle);
        DeleteFileW(tempFile);
        return result;
    }
    auto child = createWindowsChild(arguments, nullHandle, fileHandle, nullHandle);
    CloseHandle(fileHandle);
    CloseHandle(nullHandle);
    if (child.process == nullptr)
    {
        DeleteFileW(tempFile);
        return result;
    }
    result.exitCode = waitForProcess(child.process);
    HANDLE readHandle = CreateFileW(tempFile, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (readHandle != INVALID_HANDLE_VALUE)
    {
        char buffer[4096];
        for (;;)
        {
            DWORD count = 0;
            if (!ReadFile(readHandle, buffer, sizeof(buffer), &count, nullptr) || count == 0)
            {
                break;
            }
            result.output.append(buffer, count);
        }
        CloseHandle(readHandle);
    }
    DeleteFileW(tempFile);
    return result;
#else
    int pipeFds[2] = {-1, -1};
    if (pipe(pipeFds) != 0)
    {
        return result;
    }
    vector<char*> argv;
    argv.reserve(arguments.size() + 1);
    for (const auto& argument: arguments)
    {
        argv.push_back(const_cast<char*>(argument.c_str()));
    }
    argv.push_back(nullptr);
    const auto devNull = open("/dev/null", O_RDWR);
    const pid_t pid = fork();
    if (pid < 0)
    {
        close(pipeFds[0]);
        close(pipeFds[1]);
        if (devNull >= 0) close(devNull);
        return result;
    }
    if (pid == 0)
    {
        close(pipeFds[0]);
        runChild(argv, devNull >= 0 ? devNull : -1, pipeFds[1], devNull >= 0 ? devNull : -1);
    }
    close(pipeFds[1]);
    if (devNull >= 0)
    {
        close(devNull);
    }
    char buffer[4096];
    for (;;)
    {
        const auto count = read(pipeFds[0], buffer, sizeof(buffer));
        if (count > 0)
        {
            result.output.append(buffer, static_cast<size_t>(count));
            continue;
        }
        if (count < 0 && errno == EINTR)
        {
            continue;
        }
        break;
    }
    close(pipeFds[0]);
    result.exitCode = waitExitCode(pid);
    return result;
#endif
}

int runProcess(const vector<string>& arguments, const string& logFile, const bool appendToLog, const bool discardOutput)
{
    if (arguments.empty())
    {
        return -1;
    }
#if defined(_WIN32)
    // Capture through a temporary file rather than an inherited log-file handle. OpenSSH on
    // Windows resets stdout to offset 0 and hangs on anonymous pipes, so either a pipe or a
    // shared file handle loses or blocks its output; append the captured bytes ourselves.
    wchar_t tempPath[MAX_PATH] {};
    wchar_t tempName[MAX_PATH] {};
    wstring relayFile;
    HANDLE  tempHandle = INVALID_HANDLE_VALUE;
    if (!discardOutput)
    {
        if (GetTempPathW(static_cast<DWORD>(size(tempPath)), tempPath) == 0 ||
            GetTempFileNameW(tempPath, L"xmq", 0, tempName) == 0)
        {
            return -1;
        }
        relayFile = tempName;
        tempHandle = openInheritable(tempName, GENERIC_WRITE | GENERIC_READ, TRUNCATE_EXISTING);
        if (tempHandle == INVALID_HANDLE_VALUE)
        {
            DeleteFileW(tempName);
            return -1;
        }
    }
    HANDLE nullHandle = openInheritable(L"\\\\.\\NUL", GENERIC_READ | GENERIC_WRITE, OPEN_EXISTING);
    HANDLE outputHandle = tempHandle;
    if (discardOutput)
    {
        outputHandle = openInheritable(L"\\\\.\\NUL", GENERIC_WRITE, OPEN_EXISTING);
    }
    if (nullHandle == INVALID_HANDLE_VALUE || outputHandle == INVALID_HANDLE_VALUE)
    {
        if (nullHandle != INVALID_HANDLE_VALUE) CloseHandle(nullHandle);
        if (outputHandle != INVALID_HANDLE_VALUE && outputHandle != tempHandle) CloseHandle(outputHandle);
        if (tempHandle != INVALID_HANDLE_VALUE) CloseHandle(tempHandle);
        if (!relayFile.empty()) DeleteFileW(relayFile.c_str());
        return -1;
    }
    auto child = createWindowsChild(arguments, nullHandle, outputHandle, outputHandle);
    CloseHandle(nullHandle);
    if (outputHandle != tempHandle)
    {
        CloseHandle(outputHandle);
    }
    if (tempHandle != INVALID_HANDLE_VALUE)
    {
        CloseHandle(tempHandle);
    }
    if (child.process == nullptr)
    {
        if (!relayFile.empty()) DeleteFileW(relayFile.c_str());
        return -1;
    }
    int exitCode = waitForProcess(child.process);
    if (!relayFile.empty())
    {
        HANDLE readHandle = CreateFileW(relayFile.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (readHandle != INVALID_HANDLE_VALUE)
        {
            auto copyTo = [&](const HANDLE target)
            {
                if (target == nullptr || target == INVALID_HANDLE_VALUE)
                {
                    return false;
                }
                char buffer[4096];
                for (;;)
                {
                    DWORD count = 0;
                    if (!ReadFile(readHandle, buffer, sizeof(buffer), &count, nullptr) || count == 0)
                    {
                        return true;
                    }
                    DWORD written = 0;
                    while (written < count)
                    {
                        DWORD chunk = 0;
                        if (!WriteFile(target, buffer + written, count - written, &chunk, nullptr) || chunk == 0)
                        {
                            return false;
                        }
                        written += chunk;
                    }
                }
            };
            if (!logFile.empty())
            {
                const auto path = utf8ToWide(logFile);
                if (!appendToLog)
                {
                    HANDLE truncateHandle = openInheritable(path.c_str(), GENERIC_WRITE, CREATE_ALWAYS);
                    if (truncateHandle != INVALID_HANDLE_VALUE)
                    {
                        CloseHandle(truncateHandle);
                    }
                }
                HANDLE logHandle = openInheritable(path.c_str(), FILE_APPEND_DATA, OPEN_ALWAYS);
                if (logHandle == INVALID_HANDLE_VALUE || !copyTo(logHandle))
                {
                    exitCode = -1;
                }
                if (logHandle != INVALID_HANDLE_VALUE)
                {
                    CloseHandle(logHandle);
                }
            }
            else
            {
                copyTo(GetStdHandle(STD_OUTPUT_HANDLE));
            }
            CloseHandle(readHandle);
        }
        DeleteFileW(relayFile.c_str());
    }
    return exitCode;
#else
    int inputFd = open("/dev/null", O_RDONLY);
    int outputFd = -1;
    if (!logFile.empty())
    {
        outputFd = open(logFile.c_str(), O_WRONLY | O_CREAT | (appendToLog ? O_APPEND : O_TRUNC), 0666);
        if (outputFd < 0)
        {
            if (inputFd >= 0) close(inputFd);
            return -1;
        }
    }
    else if (discardOutput)
    {
        outputFd = open("/dev/null", O_WRONLY);
        if (outputFd < 0)
        {
            if (inputFd >= 0) close(inputFd);
            return -1;
        }
    }
    vector<char*> argv;
    argv.reserve(arguments.size() + 1);
    for (const auto& argument: arguments)
    {
        argv.push_back(const_cast<char*>(argument.c_str()));
    }
    argv.push_back(nullptr);
    const pid_t pid = fork();
    if (pid < 0)
    {
        if (inputFd >= 0) close(inputFd);
        if (outputFd >= 0) close(outputFd);
        return -1;
    }
    if (pid == 0)
    {
        runChild(argv, inputFd, outputFd, outputFd);
    }
    if (inputFd >= 0)
    {
        close(inputFd);
    }
    if (outputFd >= 0)
    {
        close(outputFd);
    }
    return waitExitCode(pid);
#endif
}

vector<string> networkInterfaces()
{
    vector<string> result;
#if defined(_WIN32)
    ensureWinsock();
    ULONG size = 0;
    const auto flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    ULONG status = GetAdaptersAddresses(AF_INET, flags, nullptr, nullptr, &size);
    if (status != ERROR_BUFFER_OVERFLOW || size == 0)
    {
        return result;
    }
    vector<BYTE> buffer(size);
    auto* adapters = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data());
    if (GetAdaptersAddresses(AF_INET, flags, nullptr, adapters, &size) != NO_ERROR)
    {
        return result;
    }
    set<string> seen;
    for (auto* adapter = adapters; adapter != nullptr; adapter = adapter->Next)
    {
        if (adapter->OperStatus != IfOperStatusUp)
        {
            continue;
        }
        if (adapter->IfType != IF_TYPE_ETHERNET_CSMACD && adapter->IfType != IF_TYPE_IEEE80211)
        {
            continue;
        }
        const auto name = wideToUtf8(adapter->FriendlyName ? adapter->FriendlyName : L"");
        if (!name.empty() && seen.insert(name).second)
        {
            result.push_back(name);
        }
    }
#elif defined(__linux__)
    error_code error;
    if (filesystem::is_directory("/sys/class/net", error))
    {
        for (const auto& entry: filesystem::directory_iterator("/sys/class/net"))
        {
            error_code ignored;
            if (!entry.is_symlink(ignored) && !entry.is_directory(ignored))
            {
                continue;
            }
            const auto name = entry.path().filename().string();
            if (linuxEthernet(name) && linuxHasCarrier(name))
            {
                result.push_back(name);
            }
        }
    }
#else
    ifaddrs* list = nullptr;
    if (getifaddrs(&list) == 0)
    {
        set<string> seen;
        for (auto* item = list; item != nullptr; item = item->ifa_next)
        {
            if (item->ifa_addr == nullptr || item->ifa_addr->sa_family != AF_LINK || item->ifa_name == nullptr)
            {
                continue;
            }
            const auto name = string(item->ifa_name);
            if (nonEthernetName(name) || (item->ifa_flags & IFF_UP) == 0 || (item->ifa_flags & IFF_RUNNING) == 0)
            {
                continue;
            }
#if defined(__FreeBSD__)
            const auto* data = static_cast<const if_data*>(item->ifa_data);
            if (data == nullptr || data->ifi_type != IFT_ETHER)
            {
                continue;
            }
#endif
            if (seen.insert(name).second)
            {
                result.push_back(name);
            }
        }
        freeifaddrs(list);
    }
#endif
    sort(result.begin(), result.end());
    return result;
}

vector<string> interfaceIPv4Addresses(const string& interfaceName)
{
    vector<string> result;
#if defined(_WIN32)
    for (const auto& [name, address]: windowsAddresses())
    {
        if (name == interfaceName)
        {
            result.push_back(address);
        }
    }
#else
    ifaddrs* list = nullptr;
    if (getifaddrs(&list) != 0)
    {
        return result;
    }
    for (auto* item = list; item != nullptr; item = item->ifa_next)
    {
        if (item->ifa_addr == nullptr || item->ifa_addr->sa_family != AF_INET || item->ifa_name == nullptr)
        {
            continue;
        }
        if (interfaceName != item->ifa_name)
        {
            continue;
        }
        char text[INET_ADDRSTRLEN] {};
        const auto* address = reinterpret_cast<const sockaddr_in*>(item->ifa_addr);
        if (inet_ntop(AF_INET, &address->sin_addr, text, sizeof(text)) != nullptr)
        {
            result.push_back(text);
        }
    }
    freeifaddrs(list);
#endif
    return result;
}

} // namespace stand::platform
