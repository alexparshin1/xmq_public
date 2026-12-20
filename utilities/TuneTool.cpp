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

#include "utilities/TuneTool.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <limits>
#include <map>
#include <set>
#include <sstream>

using namespace std;
using namespace xmq;

namespace fs = std::filesystem;

namespace {

constexpr string_view managedMarker = "# Managed by xmq_tune";
constexpr const char* managedHeaderText = "# Managed by xmq_tune; rewritten by 'xmq_tune apply'.\n";
constexpr unsigned long long unlimitedValue = numeric_limits<unsigned long long>::max();

string trim(string text)
{
    const auto begin = text.find_first_not_of(" \t\r\n");
    if (begin == string::npos)
    {
        return {};
    }
    const auto end = text.find_last_not_of(" \t\r\n");
    return text.substr(begin, end - begin + 1);
}

string fileFailure(const fs::path& path, const int error, const char* action)
{
    string message = path.string() + ": " + action;
    if (error == ENOENT)
    {
        return path.string() + ": file not found";
    }
    if (error != 0)
    {
        message += "; " + string(strerror(error)) + " (errno " + to_string(error) + ")";
    }
    return message;
}

string filesystemFailure(const fs::path& path, const error_code& error, const char* action)
{
    return path.string() + ": " + action + "; " + error.message() +
           " (errno " + to_string(error.value()) + ")";
}

bool readWholeFile(const fs::path& path, string& content, string& error)
{
    errno = 0;
    ifstream input(path, ios::binary);
    if (!input)
    {
        error = fileFailure(path, errno, "is not readable");
        return false;
    }
    ostringstream buffer;
    buffer << input.rdbuf();
    if (input.bad())
    {
        error = fileFailure(path, errno, "is not readable");
        return false;
    }
    content = buffer.str();
    return true;
}

optional<string> readFirstLine(const fs::path& path, string& error)
{
    errno = 0;
    ifstream input(path);
    if (!input)
    {
        error = fileFailure(path, errno, "is not readable");
        return nullopt;
    }
    string line;
    getline(input, line);
    return trim(line);
}

bool parseUnsigned(const string& text, unsigned long long& value)
{
    const auto cleaned = trim(text);
    if (cleaned.empty() || cleaned.find_first_not_of("0123456789") != string::npos)
    {
        return false;
    }
    errno = 0;
    char* end = nullptr;
    const auto parsed = strtoull(cleaned.c_str(), &end, 10);
    if (errno != 0 || end == cleaned.c_str() || *end != 0)
    {
        return false;
    }
    value = parsed;
    return true;
}

bool parseSigned(const string& text, long long& value)
{
    const auto cleaned = trim(text);
    if (cleaned.empty())
    {
        return false;
    }
    errno = 0;
    char* end = nullptr;
    const auto parsed = strtoll(cleaned.c_str(), &end, 10);
    if (errno != 0 || end == cleaned.c_str() || *end != 0)
    {
        return false;
    }
    value = parsed;
    return true;
}

string limitText(const optional<unsigned long long>& value)
{
    if (!value.has_value())
    {
        return "unset";
    }
    if (*value == unlimitedValue)
    {
        return "unlimited";
    }
    return to_string(*value);
}

string sysctlPathString(const TunePaths& paths, const string& key)
{
    string relative = key;
    ranges::replace(relative, '.', '/');
    return (paths.procSys / relative).string();
}

struct SysctlReading
{
    bool        readable {false};
    long long   value {0};
    string      raw;
    string      key;
    string      path;
    string      error;
};

SysctlReading readSysctl(const TunePaths& paths, const string& key)
{
    SysctlReading reading;
    reading.key = key;
    reading.path = sysctlPathString(paths, key);
    const fs::path file(reading.path);
    string         error;
    const auto     line = readFirstLine(file, error);
    if (!line.has_value())
    {
        reading.error = error;
        return reading;
    }
    reading.raw = *line;
    if (!parseSigned(*line, reading.value))
    {
        reading.error = reading.path + ": expected an integer, found '" + *line + "'";
        return reading;
    }
    reading.readable = true;
    return reading;
}

void appendError(vector<string>& errors, const string& error)
{
    if (find(errors.begin(), errors.end(), error) == errors.end())
    {
        errors.push_back(error);
    }
}

bool writeRuntimeValue(const fs::path& path, const string& value, vector<string>& errors)
{
    errno = 0;
    ofstream output(path, ios::binary | ios::trunc);
    if (!output)
    {
        appendError(errors, fileFailure(path, errno, "is not writable"));
        return false;
    }
    output << value << '\n';
    output.flush();
    output.close();
    if (!output)
    {
        appendError(errors, fileFailure(path, errno, "write failed"));
        return false;
    }
    return true;
}

bool writeManagedFile(const fs::path& path, const string& content, const bool dryRun,
                      vector<string>& changes, vector<string>& errors)
{
    error_code ec;
    const bool exists = fs::exists(path, ec);
    if (ec)
    {
        appendError(errors, filesystemFailure(path, ec, "is not accessible"));
        return false;
    }
    if (exists)
    {
        string existing;
        string error;
        if (!readWholeFile(path, existing, error))
        {
            appendError(errors, error);
            return false;
        }
        if (!existing.starts_with(managedMarker))
        {
            appendError(errors, path.string() +
                               ": file exists and is not managed by xmq_tune; move it aside or merge its settings first");
            return false;
        }
        if (existing == content)
        {
            return false;
        }
    }

    if (dryRun)
    {
        changes.push_back("write " + path.string());
        return true;
    }

    const auto parent = path.parent_path();
    if (!parent.empty())
    {
        fs::create_directories(parent, ec);
        if (ec)
        {
            appendError(errors, filesystemFailure(parent, ec, "directory could not be created"));
            return false;
        }
    }

    const fs::path temporary = path.string() + ".xmq_tune.tmp";
    errno = 0;
    ofstream output(temporary, ios::binary | ios::trunc);
    if (!output)
    {
        appendError(errors, fileFailure(temporary, errno, "is not writable"));
        return false;
    }
    output << content;
    output.flush();
    output.close();
    if (!output)
    {
        appendError(errors, fileFailure(temporary, errno, "write failed"));
        fs::remove(temporary, ec);
        return false;
    }

    fs::rename(temporary, path, ec);
    if (ec)
    {
        // Windows does not replace an existing target with rename; remove it and retry.
        error_code removeError;
        fs::remove(path, removeError);
        ec.clear();
        fs::rename(temporary, path, ec);
    }
    if (ec)
    {
        appendError(errors, filesystemFailure(path, ec, "file could not be written"));
        error_code ignored;
        fs::remove(temporary, ignored);
        return false;
    }
    fs::permissions(path, fs::perms::owner_read | fs::perms::owner_write | fs::perms::group_read | fs::perms::others_read,
                    fs::perm_options::replace, ec);
    if (ec)
    {
        appendError(errors, filesystemFailure(path, ec, "permissions could not be set"));
        return false;
    }
    changes.push_back("write " + path.string());
    return true;
}

bool isEmptyRpsMask(const string& value)
{
    if (value.empty())
    {
        return true;
    }
    for (const auto character: value)
    {
        if (character != '0' && character != ',' && character != ' ')
        {
            return false;
        }
    }
    return true;
}

struct InterfaceState
{
    string name;
    string queueName;
    fs::path queueDirectory;
    string rpsCpus;
    bool   rpsCpusPresent {false};
    unsigned long long flowCount {0};
    bool   flowCountPresent {false};
};

size_t listRxQueues(const fs::path& interfaceDirectory, vector<string>& queueNames)
{
    queueNames.clear();
    error_code ec;
    const auto queues = interfaceDirectory / "queues";
    if (!fs::exists(queues, ec) || !fs::is_directory(queues, ec))
    {
        return 0;
    }
    for (fs::directory_iterator iterator(queues, ec), end; !ec && iterator != end; iterator.increment(ec))
    {
        const auto name = iterator->path().filename().string();
        if (name.starts_with("rx-") && iterator->is_directory(ec))
        {
            queueNames.push_back(name);
        }
    }
    sort(queueNames.begin(), queueNames.end());
    return queueNames.size();
}

bool isPhysicalUpInterface(const fs::path& interfaceDirectory)
{
    error_code ec;
    if (!fs::exists(interfaceDirectory / "device", ec))
    {
        return false;
    }
    string error;
    const auto state = readFirstLine(interfaceDirectory / "operstate", error);
    return state.has_value() && *state == "up";
}

InterfaceState loadInterface(const string& name, const fs::path& queueName, const fs::path& sysfsNet)
{
    InterfaceState state;
    state.name = name;
    state.queueName = queueName;
    state.queueDirectory = sysfsNet / name / "queues" / queueName;
    string error;
    if (const auto cpus = readFirstLine(state.queueDirectory / "rps_cpus", error); cpus.has_value())
    {
        state.rpsCpus = *cpus;
        state.rpsCpusPresent = true;
    }
    if (const auto flow = readFirstLine(state.queueDirectory / "rps_flow_cnt", error); flow.has_value())
    {
        state.flowCountPresent = true;
        parseUnsigned(*flow, state.flowCount);
    }
    return state;
}

bool hasUdevRuleFor(const fs::path& udevDir, const string& interfaceName)
{
    error_code ec;
    if (!fs::exists(udevDir, ec) || !fs::is_directory(udevDir, ec))
    {
        return false;
    }
    vector<fs::path> files;
    for (fs::directory_iterator iterator(udevDir, ec), end; !ec && iterator != end; iterator.increment(ec))
    {
        if (iterator->is_regular_file(ec))
        {
            files.push_back(iterator->path());
        }
    }
    sort(files.begin(), files.end());
    const string kernel = "KERNEL==\"" + interfaceName + "\"";
    for (const auto& file: files)
    {
        string content;
        string error;
        if (!readWholeFile(file, content, error))
        {
            continue;
        }
        istringstream lines(content);
        for (string line; getline(lines, line);)
        {
            if (line.find(kernel) != string::npos && line.find("rps_cpus") != string::npos)
            {
                return true;
            }
        }
    }
    return false;
}

bool parseCpuList(const string& text, set<int>& cpus)
{
    cpus.clear();
    string value = trim(text);
    if (value.empty())
    {
        return false;
    }
    size_t begin = 0;
    while (begin <= value.size())
    {
        const auto comma = value.find(',', begin);
        const auto token = trim(value.substr(begin, comma == string::npos ? string::npos : comma - begin));
        if (token.empty())
        {
            return false;
        }
        long long first = 0;
        long long last = 0;
        const auto dash = token.find('-');
        if (dash == string::npos)
        {
            if (!parseSigned(token, first) || first < 0 || first > 1000000)
            {
                return false;
            }
            last = first;
        }
        else
        {
            if (!parseSigned(token.substr(0, dash), first) ||
                !parseSigned(token.substr(dash + 1), last) ||
                first < 0 || last < first || last > 1000000)
            {
                return false;
            }
        }
        for (long long cpu = first; cpu <= last; ++cpu)
        {
            cpus.insert(static_cast<int>(cpu));
        }
        if (comma == string::npos)
        {
            break;
        }
        begin = comma + 1;
    }
    return !cpus.empty();
}

string cpuMaskHex(const set<int>& cpus)
{
    map<int, uint32_t> groups;
    for (const auto cpu: cpus)
    {
        groups[cpu / 32] |= static_cast<uint32_t>(1u) << (cpu % 32);
    }
    if (groups.empty())
    {
        return "0";
    }
    const auto highest = groups.rbegin()->first;
    ostringstream out;
    if (highest == 0)
    {
        out << hex << nouppercase << groups[0];
        return out.str();
    }
    for (int group = highest; group >= 0; --group)
    {
        if (group != highest)
        {
            out << ',';
        }
        out << hex << nouppercase << setw(8) << setfill('0') << groups[group];
    }
    return out.str();
}

bool readOnlineCpuMask(const fs::path& path, string& mask, string& error)
{
    string readError;
    const auto line = readFirstLine(path, readError);
    if (!line.has_value())
    {
        error = readError;
        return false;
    }
    set<int> cpus;
    if (!parseCpuList(*line, cpus))
    {
        error = path.string() + ": cannot parse online CPU list '" + *line + "'";
        return false;
    }
    mask = cpuMaskHex(cpus);
    return true;
}

struct InterfaceSelection
{
    vector<InterfaceState> targets;
    vector<TuneItem>       extraItems;
    vector<string>         errors;
};

InterfaceSelection selectInterfaces(const TuneOptions& options)
{
    InterfaceSelection selection;
    const auto& paths = options.paths;
    const auto& sysfsNet = paths.sysfsNet;

    const auto addTarget = [&](const string& name, const string& queueName)
    {
        selection.targets.push_back(loadInterface(name, queueName, sysfsNet));
    };

    if (!options.interfaceName.empty())
    {
        const auto interfaceDirectory = sysfsNet / options.interfaceName;
        error_code ec;
        if (!fs::exists(interfaceDirectory, ec))
        {
            const string message = interfaceDirectory.string() + ": file not found";
            selection.errors.push_back(message);
            selection.extraItems.push_back({TuneStatus::Error, "RPS " + options.interfaceName, "missing",
                                            "RPS on single-queue NIC", message});
            return selection;
        }
        vector<string> queueNames;
        const auto count = listRxQueues(interfaceDirectory, queueNames);
        if (count != 1)
        {
            selection.extraItems.push_back({TuneStatus::Skipped, "RPS " + options.interfaceName,
                                            to_string(count) + " receive queues", "RPS on single-queue NIC",
                                            "more than one receive queue already uses RSS; RPS is not needed"});
            return selection;
        }
        addTarget(options.interfaceName, queueNames.front());
        return selection;
    }

    error_code ec;
    vector<string> names;
    if (fs::exists(sysfsNet, ec) && fs::is_directory(sysfsNet, ec))
    {
        for (fs::directory_iterator iterator(sysfsNet, ec), end; !ec && iterator != end; iterator.increment(ec))
        {
            if (iterator->is_directory(ec))
            {
                names.push_back(iterator->path().filename().string());
            }
        }
    }
    sort(names.begin(), names.end());
    for (const auto& name: names)
    {
        const auto interfaceDirectory = sysfsNet / name;
        if (!isPhysicalUpInterface(interfaceDirectory))
        {
            continue;
        }
        vector<string> queueNames;
        if (listRxQueues(interfaceDirectory, queueNames) == 1)
        {
            addTarget(name, queueNames.front());
        }
    }
    return selection;
}

struct LimitsState
{
    optional<unsigned long long> hard;
    string                       source;
};

void parseLimitsFile(const fs::path& file, const string& userName, LimitsState& state)
{
    string content;
    string error;
    if (!readWholeFile(file, content, error))
    {
        return;
    }
    istringstream lines(content);
    for (string line; getline(lines, line);)
    {
        if (const auto comment = line.find('#'); comment != string::npos)
        {
            line.resize(comment);
        }
        istringstream tokens(line);
        string domain;
        string type;
        string item;
        string valueText;
        if (!(tokens >> domain >> type >> item >> valueText) || type != "hard" || item != "nofile")
        {
            continue;
        }
        if (domain != "*" && domain != userName)
        {
            continue;
        }
        unsigned long long value = 0;
        if (valueText == "unlimited")
        {
            value = unlimitedValue;
        }
        else if (!parseUnsigned(valueText, value))
        {
            continue;
        }
        state.hard = value;
        state.source = file.string();
    }
}

LimitsState readLimits(const TuneOptions& options)
{
    LimitsState state;
    error_code ec;
    if (fs::exists(options.paths.limitsFile, ec))
    {
        parseLimitsFile(options.paths.limitsFile, options.userName, state);
    }
    vector<fs::path> files;
    if (fs::exists(options.paths.limitsDir, ec) && fs::is_directory(options.paths.limitsDir, ec))
    {
        for (fs::directory_iterator iterator(options.paths.limitsDir, ec), end; !ec && iterator != end; iterator.increment(ec))
        {
            if (iterator->is_regular_file(ec) && iterator->path().extension() == ".conf")
            {
                files.push_back(iterator->path());
            }
        }
    }
    sort(files.begin(), files.end());
    for (const auto& file: files)
    {
        parseLimitsFile(file, options.userName, state);
    }
    return state;
}

struct ServiceState
{
    bool                         unitFound {false};
    fs::path                     unitPath;
    optional<unsigned long long> limit;
    string                       error;
};

void parseServiceLimitFromFile(const fs::path& file, optional<unsigned long long>& limit, string& error)
{
    string content;
    if (!readWholeFile(file, content, error))
    {
        return;
    }
    string section;
    istringstream lines(content);
    for (string line; getline(lines, line);)
    {
        const auto trimmed = trim(line);
        if (trimmed.empty() || trimmed.starts_with('#') || trimmed.starts_with(';'))
        {
            continue;
        }
        if (trimmed.starts_with('['))
        {
            section = trimmed;
            continue;
        }
        if (section != "[Service]")
        {
            continue;
        }
        const auto equals = trimmed.find('=');
        if (equals == string::npos)
        {
            continue;
        }
        const auto key = trim(trimmed.substr(0, equals));
        if (key != "LimitNOFILE")
        {
            continue;
        }
        const auto valueText = trim(trimmed.substr(equals + 1));
        if (valueText == "infinity")
        {
            limit = unlimitedValue;
            continue;
        }
        unsigned long long value = 0;
        if (parseUnsigned(valueText, value))
        {
            limit = value;
        }
        else
        {
            limit.reset();
        }
    }
}

ServiceState readService(const TunePaths& paths)
{
    ServiceState state;
    error_code ec;
    constexpr auto unitName = "xmq_server.service";
    for (const auto& directory: paths.systemdUnitDirs)
    {
        const auto candidate = directory / unitName;
        if (fs::exists(candidate, ec))
        {
            state.unitFound = true;
            state.unitPath = candidate;
            break;
        }
    }
    if (!state.unitFound)
    {
        return state;
    }
    parseServiceLimitFromFile(state.unitPath, state.limit, state.error);
    if (!state.error.empty())
    {
        return state;
    }
    vector<fs::path> dropIns;
    const auto dropInDir = paths.systemdConfigDir / "xmq_server.service.d";
    if (fs::exists(dropInDir, ec) && fs::is_directory(dropInDir, ec))
    {
        for (fs::directory_iterator iterator(dropInDir, ec), end; !ec && iterator != end; iterator.increment(ec))
        {
            if (iterator->is_regular_file(ec) && iterator->path().extension() == ".conf")
            {
                dropIns.push_back(iterator->path());
            }
        }
    }
    sort(dropIns.begin(), dropIns.end());
    for (const auto& dropIn: dropIns)
    {
        parseServiceLimitFromFile(dropIn, state.limit, state.error);
        if (!state.error.empty())
        {
            break;
        }
    }
    return state;
}

string limitsFileContent(const unsigned long long limit)
{
    ostringstream out;
    out << managedHeaderText
        << "* soft nofile " << limit << '\n'
        << "* hard nofile " << limit << '\n';
    return out.str();
}

string serviceDropInContent()
{
    ostringstream out;
    out << managedHeaderText
        << "[Service]\n"
        << "LimitNOFILE=" << TuneServiceNofile << '\n';
    return out.str();
}

void appendItem(vector<TuneItem>& items, const TuneStatus status, string name, string current, string needed, string note = {})
{
    items.push_back({status, std::move(name), std::move(current), std::move(needed), std::move(note)});
}

string neededAtLeast(const long long value)
{
    return ">= " + to_string(value);
}

} // namespace

namespace xmq {

bool TuneReport::hasDrift() const noexcept
{
    return any_of(items.begin(), items.end(), [](const TuneItem& item)
    {
        return item.status == TuneStatus::Drift;
    });
}

bool TuneReport::hasErrors() const noexcept
{
    return any_of(items.begin(), items.end(), [](const TuneItem& item)
    {
        return item.status == TuneStatus::Error;
    });
}

TuneReport checkTune(const TuneOptions& options)
{
    TuneReport report;
    const auto& paths = options.paths;

    const auto sysctlItem = [&](const string& key, const string& needed, const auto& predicate, const string& note)
    {
        const auto reading = readSysctl(paths, key);
        if (!reading.readable)
        {
            appendItem(report.items, TuneStatus::Error, key, "unreadable", needed, reading.error);
            return;
        }
        const bool ok = predicate(reading.value);
        appendItem(report.items, ok ? TuneStatus::Ok : TuneStatus::Drift, key, to_string(reading.value), needed, ok ? "" : note);
    };

    sysctlItem("net.core.somaxconn", neededAtLeast(TuneSomaxconn),
               [](const long long value) { return value >= TuneSomaxconn; },
               "persisted by xmq_tune in " + (paths.sysctlDir / "99-xmq-tune.conf").string());
    sysctlItem("net.ipv4.tcp_max_syn_backlog", neededAtLeast(TuneTcpMaxSynBacklog),
               [](const long long value) { return value >= TuneTcpMaxSynBacklog; },
               "persisted by xmq_tune in " + (paths.sysctlDir / "99-xmq-tune.conf").string());
    sysctlItem("net.ipv4.tcp_tw_reuse", to_string(TuneTcpTwReuse),
               [](const long long value) { return value == TuneTcpTwReuse; },
               "2 means loopback-only reuse on kernels 5.10+; persisted by xmq_tune in " +
                   (paths.sysctlDir / "99-xmq-tune.conf").string());

    const auto selection = selectInterfaces(options);
    for (const auto& item: selection.extraItems)
    {
        report.items.push_back(item);
    }

    string cpuMask;
    string cpuError;
    bool   cpuMaskKnown = false;
    if (!selection.targets.empty())
    {
        cpuMaskKnown = readOnlineCpuMask(paths.cpuOnline, cpuMask, cpuError);
        if (!cpuMaskKnown)
        {
            appendItem(report.items, TuneStatus::Error, "RPS CPU mask", "unreadable", "online CPU mask", cpuError);
        }
        const auto rpsFlowNeeded = static_cast<unsigned long long>(TuneRpsFlowEntries) * selection.targets.size();
        sysctlItem("net.core.rps_sock_flow_entries", neededAtLeast(static_cast<long long>(rpsFlowNeeded)),
                   [rpsFlowNeeded](const long long value) { return static_cast<unsigned long long>(value) >= rpsFlowNeeded; },
                   "persisted by xmq_tune in " + (paths.sysctlDir / "99-xmq-tune.conf").string());
    }

    for (const auto& interface: selection.targets)
    {
        const bool rpsOn = interface.rpsCpusPresent && !isEmptyRpsMask(interface.rpsCpus);
        const bool flowOk = interface.flowCount >= TuneRpsFlowEntries;
        const bool ok = rpsOn && flowOk;
        string current = "rps_cpus=";
        current += interface.rpsCpusPresent ? (interface.rpsCpus.empty() ? "empty" : interface.rpsCpus) : "missing";
        current += ", rps_flow_cnt=";
        current += interface.flowCountPresent ? to_string(interface.flowCount) : "missing";
        const string maskText = cpuMaskKnown ? cpuMask : "non-zero";
        const string needed = "rps_cpus=" + maskText + ", rps_flow_cnt>= " + to_string(TuneRpsFlowEntries);
        appendItem(report.items, ok ? TuneStatus::Ok : TuneStatus::Drift, "RPS " + interface.name + " " + interface.queueName,
                   current, needed, ok ? "" : "persist with a udev rule in " +
                                                 (paths.udevDir / "99-xmq-tune.rps.rules").string());
        const bool rulePresent = hasUdevRuleFor(paths.udevDir, interface.name);
        appendItem(report.items, rulePresent ? TuneStatus::Ok : TuneStatus::Drift,
                   "udev RPS " + interface.name, rulePresent ? "present" : "absent", "rule present",
                   rulePresent ? "" : "stored in " + (paths.udevDir / "99-xmq-tune.rps.rules").string());
    }

    const auto limits = readLimits(options);
    const bool limitsOk = limits.hard.has_value() && *limits.hard >= TuneSessionNofile;
    appendItem(report.items, limitsOk ? TuneStatus::Ok : TuneStatus::Drift, "limits.d hard nofile",
               limitText(limits.hard), neededAtLeast(static_cast<long long>(TuneSessionNofile)),
               limitsOk ? "" : "persist in " + (paths.limitsDir / "99-xmq-tune.conf").string());

    if (options.sessionHardNofile.has_value())
    {
        const auto value = *options.sessionHardNofile;
        const bool ok = value >= TuneSessionNofile;
        appendItem(report.items, ok ? TuneStatus::Ok : TuneStatus::Drift, "current session hard nofile",
                   limitText(value), neededAtLeast(static_cast<long long>(TuneSessionNofile)),
                   ok ? "" : "limits apply to a new login session; open a new SSH session or re-login after apply");
    }

    const auto service = readService(paths);
    if (!service.error.empty())
    {
        appendItem(report.items, TuneStatus::Error, "xmq_server.service LimitNOFILE", "unreadable",
                   neededAtLeast(static_cast<long long>(TuneServiceNofile)), service.error);
    }
    else if (!service.unitFound)
    {
        appendItem(report.items, TuneStatus::Skipped, "xmq_server.service LimitNOFILE", "service not installed",
                   neededAtLeast(static_cast<long long>(TuneServiceNofile)),
                   "xmq_server.service was not found in the systemd unit directories");
    }
    else
    {
        const bool ok = service.limit.has_value() && *service.limit >= TuneServiceNofile;
        appendItem(report.items, ok ? TuneStatus::Ok : TuneStatus::Drift, "xmq_server.service LimitNOFILE",
                   limitText(service.limit), neededAtLeast(static_cast<long long>(TuneServiceNofile)),
                   ok ? "" : "drop-in: " + (paths.systemdConfigDir / "xmq_server.service.d" / "99-xmq-tune.conf").string());
    }

    return report;
}

TuneApplyResult applyTune(const TuneOptions& options, const bool dryRun)
{
    TuneApplyResult result;
    const auto& paths = options.paths;

    // Read what the current values are before deciding the managed file contents. Higher current
    // values are kept: the file is a floor, not a blanket reset of a host that was tuned further.
    const auto somaxconn = readSysctl(paths, "net.core.somaxconn");
    const auto synBacklog = readSysctl(paths, "net.ipv4.tcp_max_syn_backlog");
    const auto twReuse = readSysctl(paths, "net.ipv4.tcp_tw_reuse");

    const auto selection = selectInterfaces(options);
    for (const auto& error: selection.errors)
    {
        appendError(result.errors, error);
    }

    string cpuMask;
    string cpuError;
    bool   cpuMaskKnown = false;
    if (!selection.targets.empty())
    {
        cpuMaskKnown = readOnlineCpuMask(paths.cpuOnline, cpuMask, cpuError);
        if (!cpuMaskKnown)
        {
            appendError(result.errors, cpuError);
        }
    }

    const auto rpsFlowNeeded = static_cast<unsigned long long>(TuneRpsFlowEntries) * selection.targets.size();
    const bool haveTargets = !selection.targets.empty();
    const auto rpsSock = haveTargets ? readSysctl(paths, "net.core.rps_sock_flow_entries")
                                     : SysctlReading {};

    const auto desiredAtLeast = [](const optional<SysctlReading>& reading, const long long needed)
    {
        long long current = 0;
        if (reading.has_value() && reading->readable)
        {
            current = reading->value;
        }
        return max(current, needed);
    };

    const long long desiredSomax = desiredAtLeast(somaxconn, TuneSomaxconn);
    const long long desiredSyn = desiredAtLeast(synBacklog, TuneTcpMaxSynBacklog);
    const long long desiredTwReuse = TuneTcpTwReuse;
    const long long desiredRpsSock = haveTargets ? desiredAtLeast(rpsSock, static_cast<long long>(rpsFlowNeeded)) : 0;

    const auto sysctlRuntimeChange = [&](const SysctlReading& reading, const long long desired, const string& key,
                                         vector<string>& changes, vector<string>& errors)
    {
        if (!reading.readable)
        {
            appendError(errors, reading.error);
            return false;
        }
        if (reading.value == desired)
        {
            return false;
        }
        changes.push_back("set " + key + " = " + to_string(desired));
        if (dryRun)
        {
            return true;
        }
        return writeRuntimeValue(fs::path(reading.path), to_string(desired), errors);
    };

    const bool somaxChange = sysctlRuntimeChange(somaxconn, desiredSomax, "net.core.somaxconn", result.changes, result.errors);
    const bool synChange = sysctlRuntimeChange(synBacklog, desiredSyn, "net.ipv4.tcp_max_syn_backlog", result.changes, result.errors);
    const bool twChange = sysctlRuntimeChange(twReuse, desiredTwReuse, "net.ipv4.tcp_tw_reuse", result.changes, result.errors);
    bool rpsSockChange = false;
    if (haveTargets)
    {
        rpsSockChange = sysctlRuntimeChange(rpsSock, desiredRpsSock, "net.core.rps_sock_flow_entries",
                                            result.changes, result.errors);
    }

    const auto sysctlDropIn = paths.sysctlDir / "99-xmq-tune.conf";
    error_code existsError;
    const bool managedSysctlExists = fs::exists(sysctlDropIn, existsError);
    if (somaxChange || synChange || twChange || rpsSockChange || managedSysctlExists)
    {
        // The managed file always carries the same effective values as the runtime applied here.
        ostringstream content;
        content << managedHeaderText
                << "net.core.somaxconn = " << desiredSomax << '\n'
                << "net.ipv4.tcp_max_syn_backlog = " << desiredSyn << '\n'
                << "net.ipv4.tcp_tw_reuse = " << desiredTwReuse << '\n';
        if (haveTargets)
        {
            content << "net.core.rps_sock_flow_entries = " << desiredRpsSock << '\n';
        }
        writeManagedFile(sysctlDropIn, content.str(), dryRun, result.changes, result.errors);
    }

    // Login sessions: write the managed limits file only when the effective hard limit is below the
    // floor, or when a managed file from an earlier run already exists (keep it current).
    const auto limits = readLimits(options);
    const auto limitsPath = paths.limitsDir / "99-xmq-tune.conf";
    const bool managedLimitsExists = fs::exists(limitsPath, existsError);
    const bool limitsBelow = !limits.hard.has_value() || *limits.hard < TuneSessionNofile;
    bool       limitsWritten = false;
    if (limitsBelow || managedLimitsExists)
    {
        const auto desiredLimit = limits.hard.has_value() ? max(*limits.hard, static_cast<unsigned long long>(TuneSessionNofile))
                                                         : TuneSessionNofile;
        limitsWritten = writeManagedFile(limitsPath, limitsFileContent(desiredLimit), dryRun,
                                         result.changes, result.errors);
    }
    if (limitsBelow || limitsWritten ||
        (options.sessionHardNofile.has_value() && *options.sessionHardNofile < TuneSessionNofile))
    {
        result.needRelogin = true;
    }

    // xmq_server.service: only when the unit is installed and its effective LimitNOFILE is too low.
    const auto service = readService(paths);
    if (!service.error.empty())
    {
        appendError(result.errors, service.error);
    }
    else if (service.unitFound && (!service.limit.has_value() || *service.limit < TuneServiceNofile))
    {
        const auto dropInPath = paths.systemdConfigDir / "xmq_server.service.d" / "99-xmq-tune.conf";
        const bool changed = writeManagedFile(dropInPath, serviceDropInContent(), dryRun,
                                              result.changes, result.errors);
        if (changed)
        {
            result.needServiceReload = true;
        }
    }

    // Receive packet steering: set only the values that are missing or below target. An existing
    // non-zero mask is left alone - it may have been chosen for this card's interrupt and NUMA node.
    vector<pair<string, pair<string, unsigned long long>>> udevRules;
    bool                                                   anyRuleMissing = false;
    for (const auto& interface: selection.targets)
    {
        const bool rpsOn = interface.rpsCpusPresent && !isEmptyRpsMask(interface.rpsCpus);
        const string desiredMask = rpsOn ? interface.rpsCpus : (cpuMaskKnown ? cpuMask : string());
        const auto desiredFlow = max(interface.flowCount, TuneRpsFlowEntries);

        if (rpsOn || !cpuMaskKnown)
        {
            // Nothing to set when the interface is already steered; an unreadable CPU list was
            // already reported above and leaves a missing mask unapplied.
        }
        else
        {
            result.changes.push_back("set " + (interface.queueDirectory / "rps_cpus").string() + " = " + desiredMask);
            if (!dryRun)
            {
                writeRuntimeValue(interface.queueDirectory / "rps_cpus", desiredMask, result.errors);
            }
        }
        if (interface.flowCount < TuneRpsFlowEntries)
        {
            result.changes.push_back("set " + (interface.queueDirectory / "rps_flow_cnt").string() + " = " + to_string(desiredFlow));
            if (!dryRun)
            {
                writeRuntimeValue(interface.queueDirectory / "rps_flow_cnt", to_string(desiredFlow), result.errors);
            }
        }
        if (!hasUdevRuleFor(paths.udevDir, interface.name))
        {
            anyRuleMissing = true;
        }
        udevRules.push_back({interface.name, {desiredMask, desiredFlow}});
    }

    if (!udevRules.empty())
    {
        const auto udevPath = paths.udevDir / "99-xmq-tune.rps.rules";
        const bool managedUdevExists = fs::exists(udevPath, existsError);
        if (anyRuleMissing || managedUdevExists)
        {
            // The rule file is rewritten with the queue name each interface actually has. The
            // selected targets all have exactly one queue (rx-0); names other than that cannot
            // occur here, so the queue name is fixed to rx-0 below.
            ostringstream content;
            content << managedHeaderText;
            for (const auto& rule: udevRules)
            {
                // Re-read the queue name from the selected interface rather than hard-coding it.
                string queueName = "rx-0";
                for (const auto& interface: selection.targets)
                {
                    if (interface.name == rule.first)
                    {
                        queueName = interface.queueName;
                        break;
                    }
                }
                content << "ACTION==\"add\", SUBSYSTEM==\"net\", KERNEL==\"" << rule.first
                        << "\", ATTR{queues/" << queueName << "/rps_cpus}=\"" << rule.second.first
                        << "\", ATTR{queues/" << queueName << "/rps_flow_cnt}=\"" << rule.second.second << "\"\n";
            }
            writeManagedFile(udevPath, content.str(), dryRun, result.changes, result.errors);
        }
    }

    return result;
}

string formatTuneReport(const TuneReport& report)
{
    if (report.items.empty())
    {
        return {};
    }
    const auto statusText = [](const TuneStatus status)
    {
        switch (status)
        {
            case TuneStatus::Ok: return "OK";
            case TuneStatus::Drift: return "DRIFT";
            case TuneStatus::Skipped: return "SKIP";
            case TuneStatus::Error: return "ERROR";
        }
        return "?";
    };
    size_t nameWidth = 9;
    size_t currentWidth = 7;
    size_t neededWidth = 6;
    for (const auto& item: report.items)
    {
        nameWidth = max(nameWidth, item.name.size());
        currentWidth = max(currentWidth, item.current.size());
        neededWidth = max(neededWidth, item.needed.size());
    }
    ostringstream out;
    out << left << setw(7) << "STATUS" << "  " << setw(static_cast<int>(nameWidth)) << "PARAMETER" << "  "
        << setw(static_cast<int>(currentWidth)) << "CURRENT" << "  " << setw(static_cast<int>(neededWidth)) << "NEEDED"
        << '\n';
    for (const auto& item: report.items)
    {
        out << left << setw(7) << statusText(item.status) << "  "
            << setw(static_cast<int>(nameWidth)) << item.name << "  "
            << setw(static_cast<int>(currentWidth)) << item.current << "  "
            << setw(static_cast<int>(neededWidth)) << item.needed << '\n';
        if (!item.note.empty() && item.status != TuneStatus::Ok)
        {
            out << "        " << item.note << '\n';
        }
    }
    return out.str();
}

} // namespace xmq
