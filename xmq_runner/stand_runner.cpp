/**
 * xmq_runner - runs a load-test campaign on the home stand and shows it while it runs.
 *
 * Linux, by design: the run it starts is a chain of POSIX shell scripts that restart a broker over
 * ssh, and a second implementation of that chain would be a second answer to what a run is.
 *
 * Reads only what a run already writes: a scenario's own log (MEASUREMENT-START and the
 * INTERVAL lines xmq_scn emits under --output runner), the presence of its .block, and the
 * client host's /proc. Nothing here polls the broker, and nothing here is on the run's path.
 *
 * Given the run file, it also reads the broker process's own CPU and RSS from /proc on the
 * broker's host over ssh, which is how the broker's figures appear next to the client's. Watching
 * a bare run directory contacts nothing outside this machine.
 *
 *   xmq_runner --edit [run-file]                      fill in a run and write it
 *   xmq_runner --view <run-dir>                       live, full screen
 *   xmq_runner --run <run-file>                        watch, start, stop and file
 *   xmq_runner --results [--once]                      all filed results, one line per broker-version
 *   xmq_runner --view <run-dir> --once                one plain-text status, for a script or a log
 */
#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <csignal>
#include <cstring>
#include <ctime>
#include <set>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <map>
#include <optional>
#include <regex>
#include <string>
#include <thread>
#include <vector>

#include <poll.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#include "dialog.h"
#include "frame.h"
#include "managed_run.h"
#include "run_control.h"
#include "theme.h"
#include "run_file.h"
#include "run_setup.h"
#include "run_form.h"
#include "settings_form.h"
#include "tui.h"

using namespace std;

using tui::clipTo;
using tui::padded;

namespace {

/// The runner's own name, with the XMQ release it was built from, as every screen's top line shows
/// it. The version is the runner's and not the broker under test: a FlashMQ run is still
/// `XMQ Runner 1.2.3`, and the record names the broker.
const string& runnerName()
{
    static const string name = string("XMQ Runner ") + XMQ_RUNNER_VERSION;
    return name;
}

struct Interval
{
    long   timeMs {0};
    long   count {0};
    double avgUs {0};
    optional<double> p50Us;
    double p90Us {0};
    double p95Us {0};
    double p99Us {0};
    long   rate {0};
    int    cpuPct {0};
    long   rssMb {0};
};

struct Scenario
{
    string                name;
    filesystem::path     log;
    bool                  finished {false};
    bool                  started {false};
    bool                  runPhase {false};
    size_t                measurementStarts {0};
    long                  warmupSec {30};    ///< From --warmup in the Executing: line, default 30.
    long                  durationSec {0};
    long                  windowMs {0};      ///< Width of one reported interval, from the log itself.
    size_t                ackLimit {0};      ///< ACK window from this scenario's own summary line.
    vector<Interval>      intervals;
    filesystem::path      block;
    chrono::system_clock::time_point lastWrite;
};

/// A log is small (a few hundred kB with runner output, a few MB without), and reading it whole
/// keeps the parser honest about out-of-order writes: the run appends while this reads.
string readLog(const filesystem::path& path)
{
    ifstream     input(path, ios::binary);
    string       content;
    if (!input)
    {
        return content;
    }
    input.seekg(0, ios::end);
    const auto size = input.tellg();
    input.seekg(0, ios::beg);
    content.resize(static_cast<size_t>(size));
    input.read(content.data(), size);
    return content;
}

/// The one number a watcher needs from the command line: value after "key=".
optional<double> field(const string& line, const string& key)
{
    const auto at = line.find(key + "=");
    if (at == string::npos)
    {
        return nullopt;
    }
    const auto start = at + key.size() + 1;
    const auto end = line.find_first_of(" \r\n", start);
    try
    {
        return stod(line.substr(start, end == string::npos ? string::npos : end - start));
    }
    catch (...)
    {
        return nullopt;
    }
}

/// Width of one reported interval, derived from the intervals themselves. Consecutive starts give
/// it exactly; a lone interval gives it from its own count and rate (rate = count / width). Dividing
/// the scenario duration into ten windows is only a last resort: it matches the publish phase, whose
/// window managed_run pins to durationSec * 100, but it is wrong for a Connections scenario's
/// connect phase, whose window is clientCount * paceMaker->interval() / connectIntervals - ten
/// seconds for a 500K-by-5K run, not the sixty its 600-second duration suggests.
long deriveWindowMs(const vector<Interval>& intervals, const long durationSec)
{
    if (intervals.size() > 1)
    {
        return intervals.back().timeMs - intervals[intervals.size() - 2].timeMs;
    }
    if (!intervals.empty() && intervals.back().rate > 0)
    {
        return static_cast<long>(intervals.back().count * 1000.0 / static_cast<double>(intervals.back().rate));
    }
    if (durationSec > 0 && !intervals.empty())
    {
        return durationSec * 1000 / 10;
    }
    return 0;
}

void parseScenario(Scenario& scenario)
{
    scenario.intervals.clear();
    scenario.durationSec = 0;
    scenario.started = false;
    scenario.warmupSec = 30;
    scenario.ackLimit = 0;
    const regex warmupPattern {R"(--warmup[ =]+(\d+))"};

    for (const auto& line: [&]
         {
             const auto content = readLog(scenario.log);
             vector<string> lines;
             for (size_t at = 0; at < content.size();)
             {
                 const auto end = content.find('\n', at);
                 const auto stop = end == string::npos ? content.size() : end;
                 lines.emplace_back(content.substr(at, stop - at));
                 at = stop + 1;
             }
             return lines;
         }())
    {
        if (line.starts_with("Executing:"))
        {
            smatch match;
            if (regex_search(line, match, warmupPattern))
            {
                scenario.warmupSec = stol(match[1].str());
            }
            continue;
        }
        if (line.starts_with("MEASUREMENT-START"))
        {
            // A scenario can report a connection-measurement phase before its actual publish run.
            // Each phase has its own MEASUREMENT-START; the screen shows only the latest phase,
            // rather than concatenating connection intervals with the run's intervals.
            scenario.intervals.clear();
            scenario.durationSec = 0;
            scenario.windowMs = 0;
            ++scenario.measurementStarts;
            // Traffic scenarios connect clients, warm up, then measure. With --warmup 0 there is no
            // warm-up phase. The dedicated Connections test has only one phase, which is the test.
            const bool connections = scenario.name.find("Connections") != string::npos;
            const size_t dataPhase = connections || scenario.warmupSec == 0 ? 1 : 3;
            scenario.runPhase = scenario.measurementStarts >= dataPhase || connections;
            scenario.started = true;
            if (const auto seconds = field(line, "duration_seconds"))
            {
                scenario.durationSec = static_cast<long>(*seconds);
            }
            continue;
        }
        if (line.starts_with("ACK window:"))
        {
            auto start = line.find("->");
            start = start == string::npos ? line.find(':') + 1 : start + 2;
            while (start < line.size() && (line[start] == ' ' || line[start] == '\t'))
            {
                ++start;
            }
            auto end = start;
            while (end < line.size() && isdigit(static_cast<unsigned char>(line[end])))
            {
                ++end;
            }
            if (end > start)
            {
                scenario.ackLimit = stoull(line.substr(start, end - start));
            }
            continue;
        }
        if (!line.starts_with("INTERVAL "))
        {
            continue;
        }
        if (!scenario.runPhase)
        {
            continue;
        }
        Interval interval;
        interval.timeMs = static_cast<long>(field(line, "time_ms").value_or(0));
        interval.count = static_cast<long>(field(line, "count").value_or(0));
        interval.avgUs = field(line, "avg_us").value_or(0);
        interval.p50Us = field(line, "p50_us");
        interval.p90Us = field(line, "p90_us").value_or(0);
        interval.p95Us = field(line, "p95_us").value_or(0);
        interval.p99Us = field(line, "p99_us").value_or(0);
        interval.rate = static_cast<long>(field(line, "rate").value_or(0));
        interval.cpuPct = static_cast<int>(field(line, "cpu_pct").value_or(0));
        interval.rssMb = static_cast<long>(field(line, "rss_mb").value_or(0));
        scenario.intervals.push_back(interval);
    }
    // The window width is not on the line; consecutive starts give it, and the last one is the
    // only way to know how much of the run the final line already accounts for.
    scenario.windowMs = deriveWindowMs(scenario.intervals, scenario.durationSec);
}

vector<Scenario> scanRunDir(const filesystem::path& logDir, const filesystem::path& blockDir)
{
    vector<Scenario> scenarios;
    error_code directoryError;
    if (!filesystem::is_directory(logDir, directoryError) || directoryError)
    {
        return scenarios;
    }
    const auto addLog = [&scenarios, &blockDir](const filesystem::path& logPath, const string& name)
    {
        if (logPath.extension() != ".log" || name == "run" || name.starts_with("preflight"))
        {
            return;
        }
        Scenario scenario;
        scenario.log = logPath;
        scenario.name = name;
        scenario.block = blockDir / (name + ".block");
        scenario.lastWrite = chrono::clock_cast<chrono::system_clock>(filesystem::last_write_time(logPath));

        // A .block left by an earlier attempt in the same directory would otherwise mark this run
        // as finished before it starts: it counts only if it is not older than the log beside it.
        error_code error;
        if (filesystem::exists(scenario.block, error))
        {
            const auto blockTime = chrono::clock_cast<chrono::system_clock>(filesystem::last_write_time(scenario.block, error));
            scenario.finished = !error && blockTime >= scenario.lastWrite;
        }
        scenarios.push_back(std::move(scenario));
    };

    for (const auto& entry: filesystem::directory_iterator(logDir))
    {
        if (entry.path().filename().string().starts_with(".stand-run-"))
        {
            continue;
        }
        if (entry.is_directory())
        {
            // Managed runs keep each scenario's live log in its own temporary directory.
            for (const auto& file: filesystem::directory_iterator(entry.path()))
            {
                if (file.is_regular_file() && file.path().extension() == ".log")
                {
                    addLog(file.path(), entry.path().filename().string());
                }
            }
        }
        else if (entry.is_regular_file() && entry.path().extension() == ".log")
        {
            // Bare-directory viewing reads the legacy flat layout.
            addLog(entry.path(), entry.path().stem().string());
        }
    }
    sort(scenarios.begin(), scenarios.end(),
         [](const Scenario& a, const Scenario& b) { return a.lastWrite < b.lastWrite; });
    return scenarios;
}

/// This host's CPU share and this process's resident memory: the client runs inside the runner
/// (the scenario engine is a shared library, not a child), so its RSS is read from /proc/self.
struct HostLoad
{
    double cpuPct {0};
    long   rssMb {0};
};

HostLoad sampleHostLoad()
{
    static unsigned long long lastBusy = 0;
    static unsigned long long lastTotal = 0;

    HostLoad load;
    if (ifstream stat("/proc/stat"); stat)
    {
        string cpu;
        unsigned long long busy = 0, total = 0;
        stat >> cpu;
        unsigned long long fields[10] {};
        for (auto& value: fields)
        {
            stat >> value;
        }
        // user, nice, system, idle, iowait, irq, softirq, steal
        total = fields[0] + fields[1] + fields[2] + fields[3] + fields[4] + fields[5] + fields[6] + fields[7];
        busy = total - fields[3] - fields[4];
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
    return load;
}

string humanDuration(long seconds)
{
    if (seconds < 0)
    {
        seconds = 0;
    }
    if (seconds < 60)
    {
        return to_string(seconds) + "s";
    }
    if (seconds < 3600)
    {
        return to_string(seconds / 60) + "m" + to_string(seconds % 60) + "s";
    }
    return to_string(seconds / 3600) + "h" + to_string(seconds % 3600 / 60) + "m";
}

/// The broker process's own cost, as of the last sample.
struct BrokerLoad
{
    string state {"off"};   ///< off, waiting, live, exited - what the watcher is doing, in a word.
    int    cpuPct {0};      ///< Broker process, percent of one core; may exceed 100.
    long   rssMb {0};       ///< Broker process, resident memory.
    int    ageSec {0};      ///< Seconds since the last sample, so a stopped broker is not shown as live.
};

/// One remote reading of /proc/<pid>/stat and /proc/<pid>/status.
struct ProcSample
{
    int pid {0};
    long long ticks {0};
    long rssKb {0};
};

string shellQuote(const string& text)
{
    string quoted = "'";
    for (const char character: text)
    {
        quoted += character == '\'' ? "'\\''" : string(1, character);
    }
    return quoted + "'";
}

/// The broker process under each broker name, matched the same way the managed run's sampler
/// matches it: EMQX is beam.smp, Mosquitto is mosquitto, FlashMQ is flashmq, HiveMQ is a JVM
/// started with its hivemq.jar, and anything else keeps the xmq_server default.
string brokerPgrep(const string& broker)
{
    string lower = broker;
    transform(lower.begin(), lower.end(), lower.begin(),
              [](unsigned char c) { return static_cast<char>(tolower(c)); });
    if (lower == "flashmq")
    {
        return "pgrep -x flashmq";
    }
    if (lower == "mosquitto")
    {
        return "pgrep -x mosquitto";
    }
    if (lower.starts_with("emqx"))
    {
        return "pgrep -x beam.smp";
    }
    if (lower.starts_with("hivemq"))
    {
        return "pgrep -f \"^java .*hivemq.jar\"";
    }
    return "pgrep -x xmq_server";
}

/**
 * Watches the broker process's own CPU and resident memory, read from /proc on the broker's host
 * over ssh - the same figures and the same process selection the managed run's record sampler uses
 * (managed_run.cpp), so the live line and the record cannot disagree.
 *
 * CPU is differenced between samples rather than asked of ps: ps reports an average over the whole
 * life of the process, and a broker started before the run is not the run.
 *
 * A sample that finds no process - the broker is restarting, or its host refuses the connection -
 * leaves the last figures and ages them, so a stopped broker reads as a stale figure and not as
 * live numbers from the past.
 */
class BrokerWatch final
{
public:
    ~BrokerWatch()
    {
        stop();
    }

    void start(const string& server, const string& broker, const string& sshUser = {})
    {
        m_server = server;
        m_sshUser = sshUser;
        m_broker = broker;
        m_load.state = "waiting";
        m_lastAt = chrono::steady_clock::now();
    }

    void stop()
    {
        m_server.clear();
        m_sshUser.clear();
        m_load.state = "off";
    }

    /// One ssh round per call; the screen calls this at most once per tick.
    void refresh()
    {
        if (m_server.empty())
        {
            return;
        }
        // ConnectTimeout and stdin from nowhere: the screen calls this synchronously once per tick,
        // and an unreachable broker host must not freeze the keyboard for ssh's default two minutes.
        const auto command = "ssh -o BatchMode=yes -o ConnectTimeout=5 " + shellQuote(stand::sshTarget(m_server, m_sshUser)) +
                             " 'pid=$(" + brokerPgrep(m_broker) + " | head -1);"
                             " [ -n \"$pid\" ] || exit 0;"
                             " echo $pid;"
                             " awk \"{print \\$14 + \\$15}\" /proc/$pid/stat;"
                             " awk \"/VmRSS/{print \\$2}\" /proc/$pid/status;"
                             " getconf CLK_TCK' </dev/null 2>/dev/null";
        int pid = 0;
        long long ticks = 0;
        long rssKb = 0;
        int hz = 0;
        if (FILE* pipe = popen(command.c_str(), "r"); pipe != nullptr)
        {
            if (fscanf(pipe, "%d %lld %ld %d", &pid, &ticks, &rssKb, &hz) == 4 && hz > 0)
            {
                const auto now = chrono::steady_clock::now();
                if (m_last.pid != pid)
                {
                    // A restarted broker has no history yet; the next sample starts the rate.
                    m_last = {pid, ticks, rssKb};
                    m_lastAt = now;
                    m_load.cpuPct = 0;
                    m_load.rssMb = rssKb / 1024;
                }
                else if (now > m_lastAt)
                {
                    const auto elapsedMs = chrono::duration_cast<chrono::milliseconds>(now - m_lastAt).count();
                    const auto cpuPct = static_cast<double>(ticks - m_last.ticks) * 100.0 /
                                        (static_cast<double>(hz) * static_cast<double>(elapsedMs) / 1000.0);
                    m_load.cpuPct = static_cast<int>(cpuPct + 0.5);
                    m_load.rssMb = rssKb / 1024;
                    m_last = {pid, ticks, rssKb};
                    m_lastAt = now;
                }
                m_load.state = "live";
                m_load.ageSec = 0;
                return;
            }
            pclose(pipe);
        }
        // No process this tick: keep the last figures and let them age.
        if (m_load.state == "live")
        {
            const auto ageSec = chrono::duration_cast<chrono::seconds>(chrono::steady_clock::now() - m_lastAt).count();
            m_load.ageSec = static_cast<int>(ageSec);
        }
    }

    [[nodiscard]] const BrokerLoad& load() const
    {
        return m_load;
    }

private:
    BrokerLoad m_load;
    ProcSample m_last;
    string     m_server;
    string     m_sshUser;
    string     m_broker;
    chrono::steady_clock::time_point m_lastAt {chrono::steady_clock::now()};
};

struct Report
{
    vector<Scenario> scenarios;
    HostLoad         host;
    BrokerLoad       broker;
    bool             preflight {false};
    bool             foreign {false}; ///< Logs written by a run this screen did not start.
    size_t           current {0};
    size_t           plannedTests {0};
    long             elapsedSec {0};
    long             etaSec {0};
    // The broker's own cost as the run samples it, for a run whose watcher has no live sample
    // (no ssh to the broker host): run_scenario_set.py writes cpu, RSS and time every two seconds
    // wherever they came from.
    bool             sampled {false};
    int              sampledCpuPct {0};
    long             sampledRssMb {0};
    long             sampledAgeSec {0};
};

struct ScenarioPlan
{
    size_t count {0};
    long   durationSec {0};
};

/// The plan of a run's scenarios: how many, and how long they are declared to take. The names
/// come from the run's own scenario list, with .scn added; a set file's names are read the same
/// way run_scenario_set.py reads them.
ScenarioPlan readScenarioPlan(const vector<string>& scenarios)
{
    ScenarioPlan plan;
    if (scenarios.empty())
    {
        return plan;
    }
    const regex durationPattern {R"("duration_sec"\s*:\s*(\d+))"};
    for (const auto& scenario: scenarios)
    {
        const auto scenarioFile = stand::resolveScenarioPath(scenario);
        error_code error;
        if (!filesystem::is_regular_file(scenarioFile, error))
        {
            continue;
        }
        ++plan.count;
        smatch match;
        const auto content = readLog(scenarioFile);
        if (regex_search(content, match, durationPattern))
        {
            plan.durationSec += stol(match[1].str());
        }
    }
    return plan;
}

/// The scenarios a run is set to execute: its own array.
vector<string> scenarioNamesOf(const stand::RunSpec& spec)
{
    return spec.scenarios;
}

/// A fresh run is one whose log was written after this screen opened (or after the operator pressed
/// start). Its own intervals are what the table shows; whatever was in the directory before that is
/// a previous run and must not appear as if it had just been measured.
/// Intervals delivered by the shared worker, in the shape the table already draws. One Scenario per
/// test of the set: each carries the intervals it measured, so a table never shows one test's
/// numbers under another test's name.
vector<Scenario> liveScenarios(const stand::ManagedRun::Snapshot& live)
{
    vector<Scenario> result;
    for (const auto& entry: live.scenarios)
    {
        Scenario scenario;
        scenario.name = entry.name.empty() ? "starting" : entry.name;
        scenario.lastWrite = chrono::system_clock::now();
        scenario.durationSec = entry.durationSec;
        scenario.started = true;
        scenario.runPhase = true;
        scenario.finished = entry.finished;
        scenario.ackLimit = entry.ackLimit;
        for (const auto& item: entry.intervals)
        {
            Interval interval;
            // A final partial window can carry a negative timestamp; the table is measured from
            // the start of the run, not from before it.
            interval.timeMs = max<long>(0, duration_cast<chrono::milliseconds>(item.data.time_ms).count());
            interval.count = static_cast<long>(item.data.count);
            interval.avgUs = item.data.avg_us.count();
            interval.p50Us = item.data.p50_us.count();
            interval.p90Us = item.data.p90_us.count();
            interval.p95Us = item.data.p95_us.count();
            interval.p99Us = item.data.p99_us.count();
            interval.rate = static_cast<long>(item.data.rate);
            interval.cpuPct = static_cast<int>(item.brokerCpuPct + 0.5);
            interval.rssMb = item.brokerRssMb;
            scenario.intervals.push_back(interval);
        }
        // The engine's own window width, not the ten-window division of the duration: a Connections
        // scenario reports every clientCount * pace / connectIntervals seconds, so hard-coding
        // durationSec * 100 made a 10-second cadence march past elapsed that started at 60s.
        scenario.windowMs = deriveWindowMs(scenario.intervals, scenario.durationSec);
        result.push_back(std::move(scenario));
    }
    if (result.empty() && live.running)
    {
        // A run that has not reached its first scenario yet still wants a title.
        Scenario scenario;
        scenario.name = "starting";
        scenario.lastWrite = chrono::system_clock::now();
        scenario.started = true;
        scenario.runPhase = true;
        result.push_back(std::move(scenario));
    }
    return result;
}

Report buildReport(const filesystem::path& dir,
                   const filesystem::path& blockDir,
                   const chrono::system_clock::time_point since = chrono::system_clock::time_point {},
                   const bool managedScreen = false,
                   const bool ownRunRunning = false,
                   const vector<string>& scenarioNames = {},
                   const stand::ManagedRun::Snapshot* live = nullptr)
{
    Report report;
    report.host = sampleHostLoad();
    const bool usingLive = live && (live->running || !live->scenarios.empty());
    if (usingLive)
    {
        report.scenarios = liveScenarios(*live);
    }
    else
    {
        report.scenarios = scanRunDir(dir, blockDir);
    }
    if (managedScreen && !ownRunRunning)
    {
        // A run file is not executed just by opening its viewer. If logs are changing while this
        // screen's RunControl is idle, another process owns that output; do not present its
        // preflight or intervals as this screen's run.
        const auto recent = chrono::system_clock::now() - chrono::minutes(2);
        report.foreign = any_of(report.scenarios.begin(), report.scenarios.end(),
                                [recent](const Scenario& scenario) { return scenario.lastWrite > recent; });
        error_code error;
        const auto runLogTime = filesystem::last_write_time(dir / "run.log", error);
        report.foreign = report.foreign ||
                         (!error && chrono::clock_cast<chrono::system_clock>(runLogTime) > recent);
        report.scenarios.clear();
    }
    // Old logs are not part of a managed run. Clearing their measurements but leaving the entries
    // in the scenario list made the screen navigate through empty pages before reaching this run.
    if (since != chrono::system_clock::time_point {})
    {
        erase_if(report.scenarios, [since](const Scenario& scenario) { return scenario.lastWrite < since; });
    }
    if (!usingLive)
    {
        // parseScenario() clears intervals and re-reads a scenario log. A live scenario has no log
        // yet - its intervals came from the worker callback - so parsing it would empty the table.
        for (auto& scenario: report.scenarios)
        {
            parseScenario(scenario);
        }
    }
    // The figures the record will carry, live: the set script's sampler writes one line per two
    // seconds as "cpu rss_kb epoch", from /proc over ssh. Newest scenario wins.
    {
        auto newest = chrono::system_clock::time_point {};
        for (const auto& scenario: report.scenarios)
        {
            if (scenario.lastWrite <= newest)
            {
                continue;
            }
            auto samples = scenario.block;
            samples.replace_extension(".samples");
            const auto content = readLog(samples);
            const auto end = content.find_last_not_of("\n\r");
            if (end == string::npos)
            {
                continue;
            }
            const auto start = content.find_last_of('\n', end);
            istringstream line(content.substr(start == string::npos ? 0 : start + 1,
                                               end - (start == string::npos ? 0 : start)));
            long cpu = 0;
            long rssKb = 0;
            long at = 0;
            if (!(line >> cpu >> rssKb >> at) || at <= 0)
            {
                continue;
            }
            newest = scenario.lastWrite;
            report.sampled = true;
            report.sampledCpuPct = static_cast<int>(cpu);
            report.sampledRssMb = rssKb / 1024;
            const auto nowSeconds = static_cast<long>(chrono::system_clock::to_time_t(chrono::system_clock::now()));
            report.sampledAgeSec = max(0L, nowSeconds - at);
        }
    }
    // stand_run.py writes preflight diagnostics to run.log. They describe setup, not a load-test
    // scenario, so expose the phase as run state rather than adding it to the result table. On a
    // managed run, old scenario logs may still be in the output directory. A scenario log can be
    // created/truncated while the broker is restarting, so preflight lasts until the current
    // scenario actually reports MEASUREMENT-START, not merely until its file is touched.
    report.preflight = false;
    const auto now = chrono::system_clock::now();
    const auto currentLogSince = since == chrono::system_clock::time_point {} ? now - chrono::minutes(2) : since;
    const bool currentScenarioStarted = any_of(report.scenarios.begin(), report.scenarios.end(),
                                                [currentLogSince](const Scenario& scenario)
                                                {
                                                    return scenario.started && scenario.lastWrite >= currentLogSince;
                                                });
    if ((!managedScreen || ownRunRunning) && !currentScenarioStarted)
    {
        const auto log = dir / "run.log";
        const auto content = readLog(log);
        if (managedScreen && ownRunRunning)
        {
            // RunControl truncates run.log as it starts the script. The child can write the
            // preflight banner before start() returns, so an mtime comparison with the timestamp
            // captured by the parent would race; the active run owns this freshly truncated log.
            report.preflight = content.find("== preflight ==") != string::npos;
        }
        else
        {
            error_code error;
            const auto written = filesystem::last_write_time(log, error);
            if (!error && chrono::clock_cast<chrono::system_clock>(written) >= currentLogSince)
            {
                report.preflight = content.find("== preflight ==") != string::npos;
            }
        }
    }
    report.current = report.scenarios.size();
    long remaining = 0;
    for (size_t i = 0; i < report.scenarios.size(); ++i)
    {
        auto& scenario = report.scenarios[i];
        // A scenario is "the one running" when it is the newest log without a .block and it has
        // reported a measurement. Everything newer can only be an artefact, e.g. the empty log a
        // restart leaves behind.
        if (!scenario.finished && scenario.started)
        {
            report.current = i;
            const auto elapsedMs = scenario.intervals.empty() ? 0 : scenario.intervals.back().timeMs + scenario.windowMs;
            report.elapsedSec = scenario.durationSec > 0 ? min(elapsedMs / 1000, scenario.durationSec)
                                                         : elapsedMs / 1000;
            remaining += scenario.durationSec > 0 ? scenario.durationSec - report.elapsedSec : 0;
        }
        else if (i > report.current && scenario.durationSec > 0)
        {
            remaining += scenario.durationSec;
        }
    }
    report.etaSec = remaining;
    if (!scenarioNames.empty())
    {
        long knownDuration = 0;
        for (const auto& scenario: report.scenarios)
        {
            knownDuration += scenario.durationSec;
        }
        const auto plan = readScenarioPlan(scenarioNames);
        report.plannedTests = plan.count;
        report.etaSec += max(0L, plan.durationSec - knownDuration);
    }
    return report;
}

/// The broker line, or why there is none. A stale figure is worse than no figure: a broker that
/// stopped answering at minute three should not keep showing what it said then.
void printBroker(const BrokerLoad& broker)
{
    if (broker.state == "off")
    {
        return;
    }
    if (broker.state == "live" && broker.ageSec <= 5)
    {
        printf("broker: CPU %d%%, RSS %ldMb\n",
               broker.cpuPct, broker.rssMb);
        return;
    }
    if (broker.state == "live")
    {
        printf("broker: last figures %ds ago, CPU %d%%, RSS %ldMb\n",
               broker.ageSec, broker.cpuPct, broker.rssMb);
        return;
    }
    if (broker.state == "waiting")
    {
        printf("broker: sampling, no figures yet\n");
        return;
    }
    printf("broker: %s\n", broker.state.c_str());
}

string latencyText(long us);
string rateText(long rate);

void printOnce(const Report& report)
{
    printf("run: %zu scenario(s)\n", report.scenarios.size());
    for (size_t i = 0; i < report.scenarios.size(); ++i)
    {
        const auto& scenario = report.scenarios[i];
        if (!scenario.started)
        {
            printf("  %-44s %s\n", scenario.name.c_str(),
                   scenario.finished ? "done" : "not started");
            continue;
        }
        const auto& last = scenario.intervals.empty() ? Interval {} : scenario.intervals.back();
        const auto  elapsedSec = scenario.intervals.empty()
                                     ? 0
                                     : (last.timeMs + scenario.windowMs) / 1000;
        printf("  %-44s %-7s %3lds/%-3lds rate=%-7s avg=%-7s p99=%-7s cpu=%3d%% rss=%4ldMb\n",
               scenario.name.c_str(), scenario.finished ? "done" : "running",
               min(elapsedSec, scenario.durationSec), scenario.durationSec,
               rateText(last.rate).c_str(), latencyText(static_cast<long>(last.avgUs)).c_str(),
               latencyText(static_cast<long>(last.p99Us)).c_str(), last.cpuPct, last.rssMb);
    }
    printf("client: cpu %.0f%%, RSS %ldMb   eta %s\n", report.host.cpuPct, report.host.rssMb,
           humanDuration(report.etaSec).c_str());
    printBroker(report.broker);
}


/// A request waiting for its confirmation. Start, stop and filing all change something that cannot
/// be undone from here - a set is long, an interrupted set is not filed, and filing replaces a
/// version's whole directory - so a key on its own only asks.
struct Pending
{
    enum class Kind
    {
        None,
        Start,
        Stop,
        File,
        Exit,
    };

    Kind kind {Kind::None};
    bool yesSelected {true};
};

string promptFor(const Pending& pending, const stand::RunControl& control)
{
    const auto& spec = control.spec();
    switch (pending.kind)
    {
        case Pending::Kind::Start:
            return "Start " + spec.file.filename().string() + "? Takes about 40 minutes.";
        case Pending::Kind::Stop:
            return "Stop the running test set? Partial results will not be filed.";
        case Pending::Kind::File:
        {
            const auto target = control.filingTarget();
            return (target.empty() ? "File results using the broker and version in the record?"
                                   : "File results to " + target + "?") +
                   string(" Existing version data will be replaced.");
        }
        case Pending::Kind::Exit:
            return "Stop the running set and quit? Partial results will not be filed.";
        case Pending::Kind::None:
            break;
    }
    return {};
}

string testPhaseText(const stand::TestPhase phase)
{
    switch (phase)
    {
        case stand::TestPhase::ConnectingClients: return "connecting clients";
        case stand::TestPhase::WarmingUp: return "warming up";
        case stand::TestPhase::Measuring: return "measuring";
        case stand::TestPhase::DisconnectingClients: return "disconnecting clients";
        case stand::TestPhase::Finished: return "finished";
    }
    return "connecting clients";
}

void printOperator(const stand::RunControl* control, const Pending& pending)
{
    if (control == nullptr)
    {
        printf("run:    watching only - no --run given, so nothing can be started from here\n");
        return;
    }

    const auto& state = control->state();
    switch (state.phase)
    {
        case stand::RunPhase::Running:
            if (state.testPhase == stand::TestPhase::Finished)
            {
                printf("run:    finished\n");
            }
            else
            {
                printf("run:    %s %s\n", testPhaseText(state.testPhase).c_str(),
                       humanDuration(state.elapsedSec).c_str());
            }
            break;
        case stand::RunPhase::Exited:
            if (state.exitCode == 0)
            {
                printf("run:    finished\n");
            }
            else
            {
                printf("run:    finished with status %d\n", state.exitCode);
            }
            break;
        case stand::RunPhase::Idle:
            printf("run:    idle\n");
            break;
        case stand::RunPhase::NoRunFile:
            printf("run:    nothing to start\n");
            break;
    }
    if (!state.lastAction.empty())
    {
        printf("        %s\n", state.lastAction.c_str());
    }
    if (!state.failure.empty())
    {
        printf("        %s\n        log: %s\n", state.failure.c_str(), state.log.c_str());
    }
    if (!state.warning.empty())
    {
        printf(" !      %s\n", state.warning.c_str());
    }

    if (pending.kind != Pending::Kind::None)
    {
        printf("\n\033[1m%s\033[0m\n", promptFor(pending, *control).c_str());
        return;
    }

    printf("\ns start%s   x stop%s   f file result%s\n",
           control->canStart() ? "" : " (unavailable)",
           control->canStop() ? "" : " (unavailable)",
           control->canFile() ? "" : " (unavailable)");
}


string left2(const string& text, const size_t width)
{
    const auto clipped = text.substr(0, width);
    return clipped + string(width - clipped.size(), ' ');
}

string right2(const string& text, const size_t width)
{
    const auto clipped = text.size() > width ? text.substr(text.size() - width) : text;
    return string(width - clipped.size(), ' ') + clipped;
}

/// One line of the framed screen: the text, and the palette entry it is drawn in.
struct ScreenLine
{
    string      text;
    const char* color {theme::dialog};
};

struct TestResult
{
    bool   valid {false};
    long   averageUs {0};   ///< Whole-run mean latency from the Average row.
    long   medianUs {0};    ///< xmq_scn's median of interval latencies.
    optional<long> p50Us;   ///< From the Average row's percentile columns, when the table has them.
    optional<long> p90Us;
    optional<long> p95Us;
    optional<long> p99Us;
    size_t samples {0};
    long   minUs {0};
    long   maxUs {0};
    vector<long> values;    ///< Interval latencies, in order.
};

TestResult readTestResult(const filesystem::path& path)
{
    TestResult result;
    ifstream input(path);
    if (!input)
    {
        return result;
    }
    string line;
    bool inValues = false;
    while (getline(input, line))
    {
        string rest = line;
        const auto first = rest.find_first_not_of(" \t\r");
        if (first == string::npos)
        {
            continue;
        }
        rest.erase(0, first);
        while (!rest.empty() && (rest.back() == '\r' || rest.back() == ' '))
        {
            rest.pop_back();
        }
        if (rest.find("\xE2\x94\x80") != string::npos)
        {
            inValues = !inValues;
            continue;
        }
        istringstream fields(rest);
        string key;
        fields >> key;
        if (key == "Average")
        {
            // The row carries the mean first, then p50/p90/p95/p99 once the table has those
            // columns; tables from before them carry the mean alone, with or without the count in
            // front. Every microsecond value is collected in order and the positions are read, so
            // both layouts parse, and a table in another unit leaves a dash rather than a number
            // wrong by a factor of a thousand.
            vector<long> values;
            string       token;
            while (fields >> token)
            {
                if (token.size() > 2 && token.ends_with("us") &&
                    token.find_first_not_of("0123456789") == token.size() - 2)
                {
                    values.push_back(stol(token.substr(0, token.size() - 2)));
                }
            }
            if (!values.empty())
            {
                result.averageUs = values[0];
                result.valid = true;
                if (values.size() >= 5)
                {
                    result.p50Us = values[1];
                    result.p90Us = values[2];
                    result.p95Us = values[3];
                    result.p99Us = values[4];
                }
            }
        }
        else if (key == "p50" || key == "Median")
        {
            fields >> key;
            if (key.size() > 2 && key.back() == 's')
            {
                result.medianUs = stol(key.substr(0, key.size() - 2));
            }
        }
        else if (key == "p95" || key == "p99")
        {
            string latency;
            fields >> latency;
            // xmq_scn writes microseconds and nothing else. A value in another unit is left unread
            // rather than rescaled, so a table that changes unit shows a dash instead of a number
            // that is wrong by a factor of a thousand.
            if (latency.size() > 2 && latency.ends_with("us") &&
                latency.find_first_not_of("0123456789") == latency.size() - 2)
            {
                auto& percentile = key == "p95" ? result.p95Us : result.p99Us;
                percentile = stol(latency.substr(0, latency.size() - 2));
            }
        }
        else if (inValues && key.find_first_of("0123456789") == 0 && key.size() > 2 &&
                 key.back() == 'm' && key[key.size() - 2] == 's')
        {
            string count, latency;
            fields >> count >> latency;
            if (latency.size() > 2 && latency.back() == 's' && latency[latency.size() - 2] == 'u')
            {
                result.values.push_back(stol(latency.substr(0, latency.size() - 2)));
            }
        }
        else if (key == "interval" && rest.find("median ") != string::npos)
        {
            const auto at = rest.find("range ");
            if (at != string::npos)
            {
                const auto dash = rest.find('-', at);
                if (dash != string::npos)
                {
                    result.minUs = stol(rest.substr(at + 6, dash - at - 6));
                    auto maxText = rest.substr(dash + 1);
                    const auto unit = maxText.find("us");
                    if (unit != string::npos)
                    {
                        result.maxUs = stol(maxText.substr(0, unit));
                    }
                }
            }
            const auto over = rest.find(" over ");
            if (over != string::npos)
            {
                result.samples = static_cast<size_t>(stoul(rest.substr(over + 6)));
            }
        }
    }
    return result;
}

struct ComparisonRow
{
    string name;
    TestResult first;
    TestResult second;
};

string resultPath(const string& version)
{
    // A bare version means XMQ; other brokers are named as Broker/version.
    return version.find('/') == string::npos ? "XMQ/" + version : version;
}

string screenText(string text);

string resultLabel(const string& version)
{
    auto label = resultPath(version);
    label[label.find('/')] = ' ';
    return screenText(label);
}

/// Compares two filed result directories, whatever environment and broker they belong to. The
/// labels are only for the message and the table headings, never for finding the files.
vector<ComparisonRow> compareDirectories(const filesystem::path& first, const filesystem::path& second,
                                         const string& firstLabel, const string& secondLabel,
                                         string& problem)
{
    vector<ComparisonRow> rows;
    set<string> firstTests, secondTests;
    const auto collect = [](const filesystem::path& directory, set<string>& tests)
    {
        error_code error;
        for (filesystem::directory_iterator it(directory, error), end; !error && it != end; it.increment(error))
        {
            if (it->path().extension() == ".txt" && it->is_regular_file(error))
            {
                tests.insert(it->path().stem().string());
            }
        }
    };
    collect(first, firstTests);
    collect(second, secondTests);
    // Every test from either set gets a row. A campaign before a scenario was added (or after one
    // was renamed) must still be visible, with a dash where there is no measurement to compare;
    // dropping the row hides the difference between the two sets entirely.
    vector<string> names;
    set_union(firstTests.begin(), firstTests.end(), secondTests.begin(), secondTests.end(),
              back_inserter(names));
    for (const auto& name: names)
    {
        auto row = ComparisonRow {name, readTestResult(first / (name + ".txt")),
                                  readTestResult(second / (name + ".txt"))};
        if (row.first.valid || row.second.valid)
        {
            rows.push_back(std::move(row));
        }
    }
    if (rows.empty())
    {
        problem = "No completed tests in either " + firstLabel + " or " + secondLabel;
    }
    return rows;
}

/// One side of --compare: "<env>:<broker>/<version>". The environment is Bench unless named, so
/// "XMQ/1.2.1" and a bare "1.2.1" read exactly as they did before.
bool comparisonSide(const string& text, string& env, string& path)
{
    const auto colon = text.find(':');
    if (colon == string::npos)
    {
        env = "Bench";
        path = text;
    }
    else
    {
        env = text.substr(0, colon);
        path = text.substr(colon + 1);
        if (env.empty() || env == "." || env == ".." || env.find_first_of("/\\") != string::npos)
        {
            return false;
        }
    }
    path = resultPath(path);
    return true;
}

vector<ComparisonRow> compareVersions(const string& first, const string& second, string& firstLabel,
                                      string& secondLabel, string& problem)
{
    string firstEnv, secondEnv, firstPath, secondPath;
    if (!comparisonSide(first, firstEnv, firstPath) || !comparisonSide(second, secondEnv, secondPath))
    {
        problem = "a comparison side is <env>:<broker>/<version>, with env Bench, AWS or another XMQ_ENV name";
        return {};
    }
    // The label names the environment too: home-stand and AWS numbers are different instruments,
    // and the heading is where a reader learns which one a column came from.
    firstLabel = firstEnv + " " + resultLabel(firstPath);
    secondLabel = secondEnv + " " + resultLabel(secondPath);
    return compareDirectories(stand::resultsDirectoryForEnv(firstEnv) / firstPath,
                              stand::resultsDirectoryForEnv(secondEnv) / secondPath, firstLabel,
                              secondLabel, problem);
}

string percentDifference(long first, long second)
{
    if (first == 0)
    {
        return "n/a";
    }
    const auto value = static_cast<double>(second - first) * 100 / first;
    ostringstream text;
    // A hundred percent or more is a different regime, and the decimal only makes the cell wide:
    // "+1250%" reads at a glance where "+1250.0%" wraps.
    text << fixed << setprecision(fabs(value) >= 100 ? 0 : 1) << value << '%';
    return text.str();
}

/// A latency in the unit that keeps the cell short: microseconds up to ten, then milliseconds to
/// one decimal, whole milliseconds to a hundred, and seconds above one. Ten thousand microseconds
/// is where the fifth digit starts costing a column for a precision nobody reads at a glance.
string latencyText(const long us)
{
    ostringstream text;
    if (us >= 1000000)
    {
        text << fixed << setprecision(1) << us / 1000000.0 << "s";
    }
    else if (us >= 100000)
    {
        text << (us + 500) / 1000 << "ms";
    }
    else if (us >= 10000)
    {
        text << fixed << setprecision(1) << us / 1000.0 << "ms";
    }
    else
    {
        text << us << "us";
    }
    return text.str();
}

/// The later result's value for a metric and how far it moved from the baseline, e.g.
/// "370us, -6.6%". A missing side is a dash, never a zero: no measurement is not a measurement
/// of 0. The baseline's own values stay in its file; the table names it and shows the deltas.
string comparedCell(const optional<long> first, const optional<long> second)
{
    if (!second)
    {
        return "-";
    }
    auto text = latencyText(*second);
    if (first)
    {
        text += ", " + percentDifference(*first, *second);
    }
    return text;
}

optional<long> p50Of(const TestResult& result)
{
    if (result.p50Us)
    {
        return result.p50Us;
    }
    return result.medianUs != 0 ? optional<long>(result.medianUs) : nullopt;
}

optional<long> averageOf(const TestResult& result)
{
    return result.valid ? optional<long>(result.averageUs) : nullopt;
}

/// The baseline's four values in the order of the metric columns: "246/199/278/660us". One unit
/// is printed for the whole tuple when all four share it; a value in another unit keeps its own.
string baselineCell(const TestResult& result)
{
    const array<optional<long>, 4> values {averageOf(result), p50Of(result), result.p90Us, result.p99Us};
    vector<string>                 texts;
    for (const auto value: values)
    {
        texts.push_back(value ? latencyText(*value) : string {"-"});
    }
    string suffix;
    bool   common = true;
    bool   any = false;
    for (const auto& text: texts)
    {
        if (text == "-")
        {
            continue;
        }
        any = true;
        const auto unit = text.substr(text.find_first_not_of("0123456789."));
        if (suffix.empty())
        {
            suffix = unit;
        }
        else if (suffix != unit)
        {
            common = false;
        }
    }
    if (!any)
    {
        return "-";
    }
    string joined;
    for (size_t i = 0; i < texts.size(); ++i)
    {
        auto text = texts[i];
        if (common && text != "-")
        {
            text = text.substr(0, text.size() - suffix.size());
        }
        joined += (i == 0 ? "" : "/") + text;
    }
    return common ? joined + suffix : joined;
}

/// The column heading names the first result without its environment: the status line above
/// already says which environment the comparison came from.
string baselineHeader(const string& label)
{
    for (const auto* prefix: {"Bench ", "AWS "})
    {
        if (label.starts_with(prefix))
        {
            return label.substr(string(prefix).size());
        }
    }
    return label;
}

array<string, 6> comparisonCells(const ComparisonRow& row)
{
    return {row.name, baselineCell(row.first),
            comparedCell(averageOf(row.first), averageOf(row.second)),
            comparedCell(p50Of(row.first), p50Of(row.second)),
            comparedCell(row.first.p90Us, row.second.p90Us),
            comparedCell(row.first.p99Us, row.second.p99Us)};
}

void drawComparison(tui::Frame& frame, const vector<ComparisonRow>& rows, const string& firstLabel,
                    const string& secondLabel, size_t chosen, int width, int height)
{
    frame.resize(width, height);
    frame.clear(theme::desktop);
    frame.put(1, 1, theme::status, string(static_cast<size_t>(width), ' '));
    frame.put(1, 2, theme::statusKey, "compare " + firstLabel + " -> " + secondLabel);
    if (width < 8 || height < 8)
    {
        frame.flush();
        return;
    }
    const auto left = 1;
    const auto inner = width - 2;
    const auto bottom = height - 1;
    string border;
    for (int i = 0; i < width - 2; ++i)
    {
        border += "═";
    }
    frame.put(2, left, theme::frame, "╔" + border + "╗");
    for (int row = 3; row < bottom; ++row)
    {
        frame.put(row, left, theme::frame, "║");
        frame.put(row, width, theme::frame, "║");
    }
    frame.put(bottom, left, theme::frame, "╚" + border + "╝");
    frame.put(2, 3, theme::frameActive, clipTo(" Comparison ", inner - 2));

    // One line per test: the baseline's four values under its own name, then the same metrics for
    // the result it is compared with, each as "value, difference from the baseline". The widths
    // come from the values, not from a guess: a Mosquitto comparison carries milliseconds and
    // four-digit percentages, and fixed columns would push the last one off the screen.
    array<int, 6> widths {10, tui::columnsOf(baselineHeader(firstLabel)) + 1, 4, 4, 4, 4};
    for (const auto& row: rows)
    {
        const auto cells = comparisonCells(row);
        for (size_t i = 0; i < widths.size(); ++i)
        {
            widths[i] = max(widths[i], tui::columnsOf(cells[i]) + 1);
        }
    }
    const auto fixed = widths[1] + widths[2] + widths[3] + widths[4] + widths[5];
    widths[0] = max(10, inner - 6 - fixed);
    // The row is one surface, as in the run watcher's table: columns are separated by a space in
    // the row's own colour, not by a gap of desktop blue showing through between cells.
    const auto drawColumns = [&](const int row, const array<string, 6>& cells, const char* color)
    {
        string text = " " + padded(cells[0], widths[0]);
        for (size_t i = 1; i < cells.size(); ++i)
        {
            text += " " + padded(cells[i], widths[i]);
        }
        frame.put(row, 2, color, padded(text, width - 2));
    };
    drawColumns(4, {"Test", baselineHeader(firstLabel), "avg", "p50", "p90", "p99"}, theme::header);
    const auto room = static_cast<size_t>(max(0, bottom - 7));
    const auto rowsPerPage = room == 0 ? size_t {1} : room;
    const auto firstRow = min(chosen / rowsPerPage * rowsPerPage,
                              rows.size() > room ? rows.size() - room : size_t {0});
    for (size_t i = 0; i < room && firstRow + i < rows.size(); ++i)
    {
        const auto& row = rows[firstRow + i];
        const auto  color = firstRow + i == chosen ? theme::fileListSelected : theme::fileList;
        drawColumns(5 + static_cast<int>(i), comparisonCells(row), color);
    }
    if (rows.empty())
    {
        frame.put(6, 3, theme::warningDesktop, clipTo("No comparable tests", inner - 4));
    }
    frame.put(height, 1, theme::status, string(static_cast<size_t>(width), ' '));
    tui::putMarked(frame, height, 2, theme::status, theme::statusKey, "~↑/↓~ move   ~F9~ About   ~F10~ Back");
    frame.flush();
}

void drawAlert(tui::Frame& frame, const int width, const int height, const string& message,
               const bool yesSelected, const vector<string>& buttons = {"~Y~es", "Cancel"},
               const string& yesLabel = "Yes")
{
    if (width < 28 || height < 9)
    {
        frame.put(max(1, height / 2), 1, theme::dialog, clipTo(message, width));
        frame.put(max(1, height / 2 + 1), 1, theme::dialog,
                  clipTo(yesSelected ? "[" + yesLabel + "]   Cancel" : " " + yesLabel + "   [Cancel]", width));
        return;
    }
    const int boxWidth = min(58, width - 3);
    const int textWidth = boxWidth - 6;
    vector<string> lines;
    auto rest = message;
    while (!rest.empty() && static_cast<int>(lines.size()) < height - 8)
    {
        auto line = clipTo(rest, textWidth);
        if (line.size() < rest.size())
        {
            const auto space = line.rfind(' ');
            if (space != string::npos && space != 0)
            {
                line.resize(space);
            }
        }
        rest.erase(0, line.size());
        rest.erase(0, rest.find_first_not_of(' '));
        lines.push_back(std::move(line));
    }
    if (!rest.empty())
    {
        lines.back() = clipTo(lines.back(), textWidth - 1) + "…";
    }
    const int boxHeight = static_cast<int>(lines.size()) + 6;
    tui::Dialog dialog(frame, width, height, boxWidth, boxHeight, " Confirm ", buttons);
    for (size_t i = 0; i < lines.size(); ++i)
    {
        dialog.line(static_cast<int>(i), lines[i]);
    }
    dialog.drawButtons(yesSelected ? 0 : 1);
}

/// The About box: the runner's name and copyright, shown on every screen from F9.
void showAbout(tui::Frame& frame, tui::Terminal& terminal)
{
    // Two lines, both centred: the runner's name with the version matching the overall XMQ release,
    // then the copyright on its own line.
    static const string name = runnerName() + ".";
    static const string copy = "(C)2026 Alexey Parshin.";
    const auto          width = terminal.width();
    const auto          height = terminal.height();
    vector<string>      lines { name, copy };
    const auto boxWidth = min(static_cast<int>(max(name.size(), copy.size())) + 6, width - 3);
    const auto boxHeight = static_cast<int>(lines.size()) + 6;
    tui::Dialog dialog(frame, width, height, boxWidth, boxHeight, " About ", {"Close"});
    // line() pads to the full content width with only leading spaces, so center each line here:
    // content width is the box minus the three border columns on each side.
    const auto contentWidth = boxWidth - 6;
    for (size_t i = 0; i < lines.size(); ++i)
    {
        const auto& text = lines[i];
        const auto  widthOf = tui::columnsOf(text);
        if (contentWidth <= widthOf)
        {
            dialog.line(static_cast<int>(i), text);
            continue;
        }
        const auto  leading = (contentWidth - widthOf) / 2;
        const auto  trailing = contentWidth - leading - widthOf;
        dialog.line(static_cast<int>(i), string(leading, ' ') + text + string(trailing, ' '));
    }
    dialog.drawButtons(0);
    frame.flush();
    // Any key closes it, and the caller's next draw replaces the box. A resize closes it too: the
    // caller then redraws its own screen at the new size and the box, if wanted, is opened again.
    while (tui::Terminal::terminateFlag() == 0)
    {
        const auto press = terminal.readKey(200);
        if (terminal.takeResized())
        {
            return;
        }
        if (press.key != tui::Key::None)
        {
            return;
        }
    }
}

/// The client, broker and run lines, as the screen shows them. Separate from the drawing so that
/// --once can print the same words without a frame around them.
/// What the run is doing, as the lines above the table: the client it is loading from, the broker
/// it is loading, and the run itself. Above the table because the table's height changes with the
/// run's own output, and a line that moves is a line that gets misread.
vector<ScreenLine> infoLines(const Report& report, const stand::RunControl* control,
                             const Scenario& scenario)
{
    vector<ScreenLine> lines;

    // The broker under test, by name and version, above the client's figures.
    if (control != nullptr)
    {
        const auto& spec = control->spec();
        const auto broker = spec.broker.empty() ? string("XMQ") : spec.broker;
        const auto version = spec.version.empty() ? string("unknown") : spec.version;
        lines.push_back({broker + " " + version, theme::desktop});
    }

    ostringstream client;
    client << "client: CPU " << static_cast<int>(report.host.cpuPct) << "%, RSS " << report.host.rssMb << "Mb";
    // No estimate until something is running: an eta computed from an abandoned run's last window
    // is a number about nothing.
    if (report.etaSec > 0)
    {
        client << ", ETA " << humanDuration(report.etaSec);
    }
    lines.push_back({client.str(), theme::desktop});

    const auto brokerLive = report.broker.state == "live" && report.broker.ageSec <= 5;
    if (!brokerLive && report.sampled)
    {
        // The watcher has no live sample - the broker host is unreachable from here, or the
        // broker is restarting - while the run's own sampler records its CPU and RSS every two
        // seconds. The line says the same thing the record carries, in the same colour as the rest
        // of the text: an old sample is still a figure, not a fault.
        ostringstream broker;
        broker << "broker: CPU " << report.sampledCpuPct << "%, RSS " << report.sampledRssMb << "Mb";
        lines.push_back({broker.str(), theme::desktop});
    }
    else switch (report.broker.state == "live" ? (report.broker.ageSec <= 5 ? 0 : 1) : 2)
    {
        case 0:
        {
            ostringstream broker;
            broker << "broker: CPU " << report.broker.cpuPct << "%, RSS " << report.broker.rssMb << "Mb";
            lines.push_back({broker.str(), theme::desktop});
            break;
        }
        case 1:
            lines.push_back({"broker: last figures " + to_string(report.broker.ageSec) + "s ago", theme::warningDesktop});
            break;
        default:
            if (report.broker.state != "off")
            {
                lines.push_back({"broker: " + report.broker.state, theme::desktop});
            }
            break;
    }

    const string ackLine = scenario.ackLimit > 0 ? " ACK limit: " + to_string(scenario.ackLimit)
                                                 : string(" ACK limit: off");
    if (control == nullptr)
    {
        lines.push_back({"run:    watching only - no --run given, so nothing can be started here", theme::desktop});
        lines.push_back({ackLine, theme::desktop});
        return lines;
    }

    const auto& state = control->state();
    switch (state.phase)
    {
        case stand::RunPhase::Running:
            if (state.testPhase == stand::TestPhase::Finished)
            {
                lines.push_back({"run:    finished", theme::desktop});
            }
            else
            {
                lines.push_back({"run:    " + testPhaseText(state.testPhase) + " " +
                                     humanDuration(state.elapsedSec),
                                 theme::desktop});
            }
            break;
        case stand::RunPhase::Exited:
            if (state.exitCode == 0)
            {
                lines.push_back({"run:    finished", theme::desktop});
            }
            else
            {
                lines.push_back({"run:    finished with status " + to_string(state.exitCode),
                                 theme::warningDesktop});
            }
            break;
        case stand::RunPhase::Idle:
            lines.push_back({"run:    idle", theme::desktop});
            break;
        case stand::RunPhase::NoRunFile:
            lines.push_back({"run:    nothing to start", theme::desktop});
            break;
    }
    lines.push_back({ackLine, theme::desktop});
    if (!state.failure.empty())
    {
        lines.push_back({state.failure, theme::warningDesktop});
        lines.push_back({"log: " + state.log, theme::desktop});
    }
    else if (!state.lastAction.empty() && !state.lastAction.starts_with("started, logging to "))
    {
        lines.push_back({state.lastAction, theme::desktop});
    }
    if (!state.warning.empty())
    {
        lines.push_back({" ! " + state.warning, theme::warningDesktop});
    }
    return lines;
}

/// Function-key actions on the status bar: available key names are red, labels black; disabled
/// actions are both grey.
void drawKeysLine(tui::Frame& frame, const int row, const stand::RunControl* control)
{
    int column = 2;
    const auto action = [&frame, row, &column](const string& key, const string& label, const bool available)
    {
        frame.put(row, column, available ? theme::statusKey : theme::statusDim, key);
        column += tui::columnsOf(key);
        frame.put(row, column, available ? theme::status : theme::statusDim, " " + label);
        column += 1 + tui::columnsOf(label);
    };
    action("F2", "File Results", control != nullptr && control->canFile());
    frame.put(row, column, theme::status, "   ");
    column += 3;
    action("F5", "Start Test", control != nullptr && control->canStart());
    frame.put(row, column, theme::status, "   ");
    column += 3;
    action("F8", "Stop Test", control != nullptr && control->canStop());
    frame.put(row, column, theme::status, "   ");
    column += 3;
    action("F9", "About", true);
    frame.put(row, column, theme::status, "   ");
    column += 3;
    action("F10", "Quit", true);
    frame.put(row, column, theme::status, "    ⇄ Test  ⇅ Scroll");
}

/// Which test the table shows: the one somebody chose, or else the one that is running.
size_t shownScenario(const Report& report, const size_t chosen)
{
    if (report.scenarios.empty())
    {
        return 0;
    }
    if (chosen < report.scenarios.size())
    {
        return chosen;
    }
    // Follow the newest measured run, not a later scenario that is still connecting. If the new
    // run has started but has not emitted its first interval, keep the last completed result shown.
    for (size_t index = report.scenarios.size(); index > 0; --index)
    {
        const auto& scenario = report.scenarios[index - 1];
        if (scenario.runPhase && scenario.started && !scenario.finished && !scenario.intervals.empty())
        {
            return index - 1;
        }
    }
    for (size_t index = report.scenarios.size(); index > 0; --index)
    {
        const auto& scenario = report.scenarios[index - 1];
        if (scenario.runPhase && scenario.finished && !scenario.intervals.empty())
        {
            return index - 1;
        }
    }
    // Before the first measured result, show the current test as a status, even if its setup table
    // is intentionally empty.
    for (size_t index = report.scenarios.size(); index > 0; --index)
    {
        if (report.scenarios[index - 1].started && !report.scenarios[index - 1].finished)
        {
            return index - 1;
        }
    }
    // Nothing is running yet (a fresh screen, or every test already finished): the first test is
    // what the run will begin with, so that is what the table shows rather than the last one.
    return 0;
}

/// One reported interval, as a table row. The elapsed column is where the window ended, which is
/// what "how far into the scenario" means to somebody watching it.
string intervalColumns(const array<string, 10>& cells)
{
    // The rate column is seven wide: rateText() keeps a rate under a hundred thousand at one
    // decimal place ("99.9K/s") and rounds from 99.5k ("100K/s"), so nothing it returns is longer.
    constexpr array<size_t, 10> widths {11, 11, 7, 7, 7, 7, 7, 7, 5, 6};
    auto text = " " + left2(cells.front(), widths.front());
    for (size_t i = 1; i < cells.size(); ++i)
    {
        text += " " + right2(cells[i], widths[i]);
    }
    return text;
}

/// A message rate as a person reads it: thousands and millions, one decimal below a hundred
/// thousand, whole above it. A rate below a thousand stays a plain count.
string rateText(const long rate)
{
    ostringstream text;
    if (rate >= 1000000)
    {
        text << fixed << setprecision(1) << rate / 1000000.0 << "M/s";
    }
    else if (rate >= 99500)
    {
        // From 99.5k a decimal place only ever reads "100.0K/s", a hundred thousand with a tail
        // of zeros. The same figure to the nearest thousand is the honest one, and it is a
        // character shorter: the rate column does not have to be widened to hold it.
        text << (rate + 500) / 1000 << "K/s";
    }
    else if (rate >= 1000)
    {
        text << fixed << setprecision(1) << rate / 1000.0 << "K/s";
    }
    else
    {
        text << rate << "/s";
    }
    return text.str();
}

/// A count with thousands separators, the way a person reads a number: 1,234,567.
string countText(const long long value)
{
    auto       digits = to_string(value);
    const auto negative = !digits.empty() && digits.front() == '-';
    if (negative)
    {
        digits.erase(0, 1);
    }
    string text;
    for (size_t i = 0; i < digits.size(); ++i)
    {
        if (i != 0 && (digits.size() - i) % 3 == 0)
        {
            text += ',';
        }
        text += digits[i];
    }
    return negative ? "-" + text : text;
}

string intervalRow(const Scenario& scenario, const Interval& interval)
{
    const auto latency = [](double us) { return latencyText(static_cast<long>(us)); };
    return intervalColumns({
        to_string((interval.timeMs + scenario.windowMs) / 1000) + "s/" + to_string(scenario.durationSec) + "s",
        countText(interval.count), rateText(interval.rate), latency(interval.avgUs),
        interval.p50Us ? latency(*interval.p50Us) : "-", latency(interval.p90Us), latency(interval.p95Us), latency(interval.p99Us),
        to_string(interval.cpuPct) + "%", to_string(interval.rssMb) + "Mb"});
}

string testSummary(const Scenario& scenario, const int width)
{
    if (scenario.intervals.empty())
    {
        return " Summary: waiting for measured intervals";
    }
    vector<double> p50s, p95s, p99s;
    long totalCount = 0;
    long totalRate = 0;
    long totalCpu = 0;
    long peakRss = 0;
    double latencySum = 0;
    for (const auto& interval: scenario.intervals)
    {
        if (interval.p50Us)
        {
            p50s.push_back(*interval.p50Us);
        }
        p95s.push_back(interval.p95Us);
        p99s.push_back(interval.p99Us);
        totalCount += interval.count;
        latencySum += interval.avgUs * interval.count;
        totalRate += interval.rate;
        totalCpu += interval.cpuPct;
        peakRss = max(peakRss, interval.rssMb);
    }
    const auto median = [](vector<double>& values)
    {
        sort(values.begin(), values.end());
        const auto middle = values.size() / 2;
        return values.size() % 2 ? values[middle] : (values[middle - 1] + values[middle]) / 2;
    };
    const auto windows = static_cast<long>(scenario.intervals.size());
    const auto meanLatency = totalCount > 0 ? latencySum / totalCount : 0;
    const array fields {
        "Avg " + latencyText(static_cast<long>(meanLatency)),
        p50s.empty() ? string("p50 -") : "p50 " + latencyText(static_cast<long>(median(p50s))),
        "p95 " + latencyText(static_cast<long>(median(p95s))),
        "p99 " + latencyText(static_cast<long>(median(p99s))),
        "count " + countText(totalCount),
        "rate " + rateText(totalRate / windows),
        "CPU " + to_string(totalCpu / windows) + "%",
        "peak RSS " + to_string(peakRss) + "Mb"
    };
    string text;
    for (const auto& field: fields)
    {
        const auto separator = text.empty() ? string {} : string(", ");
        if (tui::columnsOf(text) + tui::columnsOf(separator) + tui::columnsOf(field) > width)
        {
            break;
        }
        text += separator + field;
    }
    return text;
}

/// A Turbo Vision window on the blue desktop: double frame with its title in the top line, a
/// shadow, the run's own lines above the table and the keys on a status line at the bottom.
/// The first table row before any interval arrives: which phase xmq_scn is in now.
string phaseRow(const Scenario& scenario)
{
    if (!scenario.started)
    {
        return scenario.finished ? "done" : "waiting";
    }
    const bool connections = scenario.name.find("Connections") != string::npos;
    if (scenario.runPhase && scenario.intervals.empty())
    {
        return "Data Collection Started";
    }
    if (!connections && scenario.warmupSec > 0 && scenario.measurementStarts == 2)
    {
        return "Warming up (" + to_string(scenario.warmupSec) + "s)";
    }
    return "starting";
}

void drawScreen(tui::Frame& frameStorage, const Report& report, const filesystem::path& dir,
                const stand::RunControl* control, const Pending& pending, const int width, const int height,
                const size_t chosen, const long scrollBack)
{
    // A run whose first log has not appeared yet has no scenario to show, but the screen still has
    // a table in it.
    static const Scenario emptyScenario;

    frameStorage.resize(width, height);
    frameStorage.clear(theme::desktop);

    auto* const frame = &frameStorage;
    const auto  put = [frame](const int row, const int column, const char* color, const string& text)
    {
        frame->put(row, column, color, text);
    };

    // Edge to edge, like a maximised Turbo Vision window: the table has as many columns as the
    // terminal can show, and the frame is the screen's own border.
    const auto left = 1;
    const auto inner = max(40, width - 2);
    const auto top = 2;
    // The frame's last line is the line above the status bar: a window that stopped short of it
    // left a strip of desktop with nothing in it.
    // Reserve the last terminal row for status even when the terminal is shorter than the
    // preferred frame. Frame contents may be clipped on a tiny screen; the keys must not vanish.
    const auto bottom = min(height - 1, max(top + 8, height - 1));

    // The strip across the top is this screen's title, not a menu: who is running and on which
    // broker host. What the run itself measures is in the record and in the run file named below.
    const bool managingRun = control != nullptr && !control->spec().file.empty();
    put(1, 1, theme::status, string(static_cast<size_t>(width), ' '));
    if (managingRun)
    {
        const auto& spec = control->spec();
        // The version is the runner's own - the XMQ release it was built from - not the broker
        // under test: a FlashMQ run is still XMQ Runner 1.2.1, and the record names the broker.
        put(1, 2, theme::status, runnerName() + "    " + spec.server);
    }
    else
    {
        put(1, 2, theme::statusKey, runnerName());
        put(1, 14, theme::status, " watching " + dir.string() + " - give --run to start one from here");
    }

    // The Run screen shows a run, never a directory's history: buildReport clears the scenarios
    // of a managed screen that this process has not started, and Results is where finished runs
    // are read. There is therefore no "earlier run" note to explain here.
    const bool runningNow = control != nullptr && control->state().phase == stand::RunPhase::Running;

    // One test at a time. A full set is five scenarios of several minutes each, so a table of all
    // of them is unreadable by the second one and unusable by the third; the arrows choose, and
    // unless somebody chooses, the table follows the test that is running. The ACK limit shown
    // below "run:" belongs to this shown scenario, not to whichever test the worker is on.
    const size_t shown = shownScenario(report, chosen);
    const auto& scenario = report.scenarios.empty() ? emptyScenario : report.scenarios[shown];

    auto info = infoLines(report, control, scenario);
    if (control && !control->state().failure.empty())
    {
        const int columns = max(1, width - 5);
        vector<ScreenLine> wrapped;
        for (const auto& line: info)
        {
            if (line.text != control->state().failure && !line.text.starts_with("log: "))
            {
                wrapped.push_back(line);
                continue;
            }
            auto rest = line.text;
            for (int part = 0; !rest.empty() && part < 3; ++part)
            {
                auto text = clipTo(rest, columns);
                if (part == 2 && text.size() < rest.size() && columns > 1)
                {
                    text = clipTo(text, columns - 1) + "…";
                    wrapped.push_back({text, line.color});
                    break;
                }
                wrapped.push_back({text, line.color});
                rest.erase(0, text.size());
            }
        }
        info = std::move(wrapped);
    }
    if (report.foreign)
    {
        info.push_back({"another process is writing here; this screen did not start it",
                        theme::warningDesktop});
    }
    // One line per info line, a blank, the test's own line, then the table's column header.
    const auto headerRow = top + 2 + static_cast<int>(info.size()) + 2;
    const auto tableTop = headerRow + 1;
    // The last row belongs to the scrollbar's lower arrow, so the rows stop above it.
    const auto tableHeight = max(1, bottom - 1 - tableTop);

    // The window is blue, like every Turbo Vision window: the run's own lines are read on the
    // desktop colour. The table is the one part on grey, because it is the part whose rows come
    // and go and a moving list needs a surface of its own.
    for (int row = top + 1; row < bottom; ++row)
    {
        put(row, left + 1, theme::desktop, string(static_cast<size_t>(inner), ' '));
    }
    const auto tableLeft = left + 1;
    const auto scrollbarColumn = left + inner;
    const auto bodyWidth = scrollbarColumn - tableLeft;
    const auto putTable = [&](int row, const char* color, const string& text)
    {
        put(row, tableLeft, color, padded(text, bodyWidth));
    };
    for (int row = tableTop; row < bottom - 1; ++row)
    {
        putTable(row, theme::dialog, {});
    }

    int row = top + 2;
    for (const auto& line: info)
    {
        put(row++, left + 2, line.color, padded(" " + line.text, inner - 2));
    }

    // Which test is on the table is `shown`/`scenario`, selected above before the info lines so
    // the ACK limit property printed there follows the same scenario.
    // Which test is on the table, and how far into it.
    {
        ostringstream text;
        // Preflight is a phase of a run that is going on now: a fresh log alone is not enough when
        // this screen controls a run, because a set that was stopped just after preflight would
        // otherwise keep saying "preflight" while nothing runs.
        if (report.foreign)
        {
            text << " run state: external activity - not started here";
        }
        else if (report.preflight && (control == nullptr || runningNow))
        {
            text << " run state: preflight";
        }
        else
        {
            const auto total = report.plannedTests != 0 ? report.plannedTests : report.scenarios.size();
            text << " test " << (report.scenarios.empty() ? 0 : shown + 1) << '/' << total << "  "
                 << scenario.name << "   ";
            if (!scenario.started)
            {
                text << (scenario.finished ? "done" : "waiting");
            }
            else
            {
                const auto elapsedSec = scenario.intervals.empty() ? 0 : (scenario.intervals.back().timeMs + scenario.windowMs) / 1000;
                text << (scenario.finished ? "done" : "running") << "  " << elapsedSec << "s/" << scenario.durationSec << "s";
            }
        }
        put(headerRow - 1, left + 2, theme::frameActive, padded(text.str(), inner - 2));
    }

    {
        const auto headings = intervalColumns({"elapsed", "count", "rate/s", "avg", "p50", "p90", "p95", "p99", "cpu", "rss"});
        putTable(headerRow, theme::header, headings);
    }

    // The intervals of that test, newest at the bottom. The default view is the newest ones; Up
    // and PageUp walk back through the ones already measured, and the count in the first row says
    // how many are above what is on screen.
    const auto rowsCount = static_cast<long>(scenario.intervals.size());
    const auto room = static_cast<long>(max(1, tableHeight));
    const auto offset = min(max(0L, scrollBack), max(0L, rowsCount - room));
    const auto last = rowsCount - offset;
    const auto first = max(0L, last - room);

    row = tableTop;
    if (first > 0 && row < bottom - 1)
    {
        putTable(row++, theme::dialog, " ... " + to_string(first) + " earlier interval(s), PageUp");
    }
    if (rowsCount == 0 && row < bottom - 1)
    {
        ostringstream text;
        text << ' ' << left2(phaseRow(scenario), 26);
        putTable(row++, theme::dialog, text.str());
    }
    for (long index = first; index < last && row < bottom - 1; ++index)
    {
        putTable(row++, theme::dialog, intervalRow(scenario, scenario.intervals[static_cast<size_t>(index)]));
    }
    if (offset > 0 && row < bottom - 1)
    {
        putTable(row, theme::dialog, " ... " + to_string(offset) + " newer interval(s), PageDown");
    }
    putTable(bottom - 1, theme::header, testSummary(scenario, bodyWidth));

    // The scrollbar down the right edge of the table, as every Turbo Vision window had one: arrows
    // at the ends, a track, and a thumb whose length is how much of the test is on screen and whose
    // place says how far back it is. It is drawn even when everything fits - a thumb that fills the
    // track is itself the answer to "is there more".
    {
        // Arrows at the ends of the column header and of the last row; the track, and the rows
        // beside it, between them.
        const auto trackTop = headerRow;
        const auto trackBottom = bottom - 1;
        const auto trackRows = max(0, trackBottom - trackTop - 1);
        const auto total = max<int64_t>(1, rowsCount);
        const auto visible = min<int64_t>(room, total);
        const auto thumbSize = max<int64_t>(1, static_cast<int64_t>(trackRows) * visible / total);
        const auto maxOffset = max<int64_t>(0, total - visible);
        const auto position = maxOffset > 0 ? (maxOffset - min<int64_t>(offset, maxOffset)) * (trackRows - thumbSize) / maxOffset : 0;

        put(trackTop, scrollbarColumn, theme::scroll, "▲");
        put(trackBottom, scrollbarColumn, theme::scroll, "▼");
        for (int index = 0; index < trackRows; ++index)
        {
            const bool inThumb = index >= position && index < position + thumbSize;
            put(trackTop + 1 + index, scrollbarColumn, theme::scroll, inThumb ? "█" : "░");
        }
    }

    // The frame, with its title in the top line and a shadow down the right and along the bottom.
    const auto boxWidth = inner + 2;
    string topLine {"╔"};
    string bottomLine {"╚"};
    const string doubleLine {"═"};
    for (int column = 0; column < inner; ++column)
    {
        topLine += doubleLine;
        bottomLine += doubleLine;
    }
    topLine += "╗";
    bottomLine += "╝";
    put(top, left, theme::frame, topLine);
    put(bottom, left, theme::frame, bottomLine);

    for (int side = top + 1; side < bottom; ++side)
    {
        put(side, left, theme::frame, "║");
        put(side, left + boxWidth - 1, theme::frame, "║");
        put(side, left + boxWidth, theme::desktopDim, " ");
    }
    put(bottom + 1, left + 2, theme::desktopDim, string(static_cast<size_t>(inner + 1), ' '));

    // The corner square is the recording lamp: the brackets belong to the frame and never change,
    // and only the block between them blinks - red while a run is in progress, the desktop's blue
    // when it is not - so that a screen glanced at from across the room says whether anything is
    // running.
    const bool recording = control != nullptr && control->state().phase == stand::RunPhase::Running;
    const auto second = chrono::duration_cast<chrono::seconds>(chrono::steady_clock::now().time_since_epoch()).count();
    put(top, left + 1, theme::frame, "[ ]");
    put(top, left + 2, recording && second % 2 == 0 ? theme::lamp : theme::lampOff, "■");
    put(top, left + inner - 2, theme::frame, "[↕]");
    const auto titlePath = control != nullptr && !control->spec().file.empty()
                               ? stand::displayPath(control->spec().file)
                               : dir.string();
    const auto title = " " + titlePath + " ";
    const auto titleRoom = inner - 10;
    put(top, left + 5 + max(0, (titleRoom - static_cast<int>(title.size())) / 2), theme::frameActive, clipTo(title, titleRoom));

    // One place for keys: always draw it on the last terminal row, regardless of how the frame
    // had to shrink to fit.
    const bool asking = pending.kind != Pending::Kind::None && control != nullptr;
    put(height, 1, theme::status, string(static_cast<size_t>(width), ' '));

    if (asking)
    {
        put(height, 2, theme::status, "←/→ Select   Enter Choose   Esc No   F9 About");
        drawAlert(frameStorage, width, height, promptFor(pending, *control), pending.yesSelected);
    }
    else
    {
        drawKeysLine(frameStorage, height, control);
    }

    // Only the rows that changed go out, so an idle second sends nothing at all.
    frame->flush();
}


int monitorRun(filesystem::path dir, const string& runFile, bool once, bool runNow = false,
               string* browserError = nullptr, const string* brokerName = nullptr,
               const string* brokerVersion = nullptr, bool askSetup = false,
               const stand::RunSpec* prepared = nullptr);
int browseRuns(const string& initialStatus = {});
int showComparison(const string& first, const string& second);
int showResults(bool once);

} // namespace

int main(int argc, char** argv)
{
    // In-process TLS scenarios write from worker threads; a peer closing early must be a write
    // error in the engine, not a SIGPIPE that takes the runner down.
    signal(SIGPIPE, SIG_IGN);
    if (argc == 1)
    {
        // A missing or empty settings file is the runner's first start: seed it with the default
        // variable set, then open Settings so the person sees and can edit it before anything
        // else runs.
        const auto settingsFile = xmq::scn::ServerSettings::settingsFile();
        error_code settingsError;
        bool       needsSeed = !filesystem::exists(settingsFile, settingsError);
        if (!needsSeed && !settingsError)
        {
            try
            {
                needsSeed = xmq::scn::ServerSettings::load(settingsFile).empty();
            }
            catch (const sptk::Exception&)
            {
                needsSeed = false; // A file that does not parse is the editor's problem, not seeding's.
            }
        }
        if (needsSeed && stand::seedServerSettings().empty())
        {
            fprintf(stderr, "xmq_runner: cannot create %s\n", stand::settingsPathText().c_str());
            return 1;
        }
        string savedStatus;
        if (needsSeed && stand::editServerSettings(false) == stand::SettingsAction::Saved)
        {
            savedStatus = "Saved " + stand::settingsPathText();
        }
        return browseRuns(savedStatus);
    }

    filesystem::path dir;
    string            runFile;
    bool              view = false;
    bool              once = false;
    bool              runNow = false;
    bool              headless = false;
    bool              managedCli = false;
    bool              compare = false;
    string            compareFirst, compareSecond;
    bool              results = false;
    bool              edit = false;
    string            editTarget;
    for (int i = 1; i < argc; ++i)
    {
        const string arg = argv[i];
        if (arg == "--edit")
        {
            edit = true;
            // An existing run file to change, or a path to write; either is optional.
            if (i + 1 < argc && argv[i + 1][0] != '-')
            {
                editTarget = argv[++i];
            }
        }
        else if (arg == "--view")
        {
            view = true; // A bare --view is accepted with --run for older commands.
            if (i + 1 < argc && argv[i + 1][0] != '-')
            {
                dir = argv[++i];
            }
        }
        else if (arg == "--run" || arg == "--run-now")
        {
            runNow = arg == "--run-now";
            if (i + 1 >= argc || argv[i + 1][0] == '-')
            {
                fprintf(stderr, "xmq_runner: %s requires a run file\n", arg.c_str());
                return 2;
            }
            runFile = argv[++i];
        }
        else if (arg == "--run-managed")
        {
            managedCli = true;
            if (i + 1 >= argc || argv[i + 1][0] == '-')
            {
                fprintf(stderr, "xmq_runner: --run-managed requires a run file\n");
                return 2;
            }
            runFile = argv[++i];
        }
        else if (arg == "--run-headless")
        {
            headless = true;
            if (i + 1 >= argc || argv[i + 1][0] == '-')
            {
                fprintf(stderr, "xmq_runner: --run-headless requires a run file\n");
                return 2;
            }
            runFile = argv[++i];
        }
        else if (arg == "--compare")
        {
            compare = true;
            if (i + 2 >= argc || argv[i + 1][0] == '-' || argv[i + 2][0] == '-')
            {
                fprintf(stderr, "xmq_runner: --compare needs two versions\n");
                return 2;
            }
            compareFirst = argv[++i];
            compareSecond = argv[++i];
        }
        else if (arg == "--results")
        {
            results = true;
        }
        else if (arg == "--once")
        {
            once = true;
        }
        else if (arg == "--help" || arg == "-h")
        {
            printf("Usage:\n"
                   "  xmq_runner                                         run a run file, browse results, compare runs\n"
                   "  xmq_runner --edit [run-file]                        fill in a run and write it\n"
                   "  xmq_runner --run <run-file> [--once]               watch, start, stop and file\n"
                   "  xmq_runner --run-headless <run-file>               run in-process via xmq_scn_worker\n"
                   "  xmq_runner --run-managed <run-file>                same, printing live interval counts\n"
                   "  xmq_runner --run-now <run-file> [--once]           ask for the broker, start, watch\n"
                   "  xmq_runner --compare [ENV:]<broker>/<version> [ENV:]<broker>/<version>\n"
                   "                                                     compare two filed result sets\n"
                   "  xmq_runner --view <run-dir> [--once]               watch only\n"
                   "  xmq_runner --results [--once]                      browse all filed results\n"
                   "\n"
                   "  No arguments:          Up/Down selects a file; F3 creates, F4 edits, F5 asks for\n"
                   "                         the broker and version, then runs; F6 opens Settings,\n"
                   "                         F7 opens Results (where F6 compares two runs); F8 deletes, F10 exits.\n"
                   "  --edit [run-file]      A form over the settings a bench run needs. F2 writes the\n"
                   "                         file; it is a Python script that execs stand_run.py, so it\n"
                   "                         runs as it stands and can be edited by hand afterwards.\n"
                   "                         Given an existing file, its values are loaded first.\n"
                   "  --view <run-dir>       Watch a run's own output: the INTERVAL lines xmq_scn writes\n"
                   "                         under --output runner, plus each scenario's .block.\n"
                   "  --run <run-file>       The run this screen may start, stop and file. It also\n"
                   "                         supplies the output directory and broker, from the --out\n"
                   "                         and --server the file already names.\n"
                   "                         Keys: s start, x stop, f file the result, q quit; each\n"
                   "                         action asks for a y first.\n"
                   "  --run-now <run-file>   Same, but opens the run setup and starts from it, with no\n"
                   "                         second F5. The broker and its version are asked there.\n"
                   "  --compare B1/V1 B2/V2  Compare completed tests in results/Bench; a side may name its\n"
                   "                         environment (AWS:XMQ/1.0.0) and a bare V means XMQ/V.\n"
                   "  --results              One line per filed <broker> <version>, Bench first then AWS;\n"
                   "                         F6 on a row compares it with another result of that same\n"
                   "                         environment.\n"
                   "  --once                 Print one plain-text status and exit, for a script or a log.\n"
                   );
            return 0;
        }
        else if (arg == "--broker")
        {
            // The flag existed for an afternoon: it named a host the run file also names, and the
            // two could disagree. Whoever typed it deserves the sentence that replaces it.
            fprintf(stderr,
                    "xmq_runner: --broker is gone - the broker comes from the run file.\n"
                    "               Use: xmq_runner --run[-now] <run-file>\n");
            return 2;
        }
        else
        {
            fprintf(stderr, "xmq_runner: unknown argument %s\n", arg.c_str());
            return 2;
        }
    }

    if ((edit && (view || !runFile.empty() || once || runNow)) || (!dir.empty() && !runFile.empty()) ||
        (results && (edit || view || compare || !dir.empty() || !runFile.empty())))
    {
        fprintf(stderr,
                "xmq_runner: choose one of --results, --compare, --edit, --run[-now] <run-file>, or --view <run-dir>\n");
        return 2;
    }

    if (edit)
    {
        stand::RunSpec spec;
        if (!editTarget.empty())
        {
            if (filesystem::exists(editTarget))
            {
                if (!stand::fromScript(editTarget, spec))
                {
                    // A directory is the mistake worth naming: it opens as a stream and reads as an
                    // empty file, which used to reach the form as a run file with no settings.
                    fprintf(stderr, filesystem::is_directory(editTarget)
                                        ? "xmq_runner: %s is a directory - give a run file path, or omit the argument\n"
                                        : "xmq_runner: cannot read %s\n",
                            editTarget.c_str());
                    return 2;
                }
                error_code pathError;
                const auto targetDir = filesystem::weakly_canonical(filesystem::path(editTarget).parent_path(), pathError);
                const auto packageDir = filesystem::weakly_canonical(stand::loadTestDirectory(), pathError);
                if (targetDir == packageDir)
                {
                    // Editing a package run file writes a user copy; the package stays untouched.
                    spec.file = stand::runDirectory() / filesystem::path(editTarget).filename();
                }
            }
            else
            {
                spec.file = editTarget;
            }
        }
        return stand::editRunFile(spec) == stand::FormAction::Saved ? 0 : 1;
    }

    if (compare)
    {
        return showComparison(compareFirst, compareSecond);
    }

    if (results)
    {
        return showResults(once);
    }

    if (managedCli)
    {
        stand::RunSpec spec;
        if (!stand::fromScript(runFile, spec))
        {
            fprintf(stderr, "xmq_runner: cannot read %s\n", runFile.c_str());
            return 2;
        }
        stand::RunControl control(spec);
        control.start();
        while (control.state().phase == stand::RunPhase::Running)
        {
            control.poll();
            const auto live = control.liveSnapshot();
            const auto current = live.scenarios.empty() ? size_t {0} : live.scenarios.back().intervals.size();
            printf("live: scenario=%s intervals=%zu tests=%zu\n", live.scenario.c_str(), current, live.scenarios.size());
            fflush(stdout);
            this_thread::sleep_for(chrono::milliseconds(1000));
        }
        printf("done: exit=%d record=%s\n", control.state().exitCode, control.state().record.c_str());
        return control.state().exitCode;
    }

    if (headless)
    {
        stand::RunSpec spec;
        if (!stand::fromScript(runFile, spec))
        {
            fprintf(stderr, "xmq_runner: cannot read %s\n", runFile.c_str());
            return 2;
        }
        try
        {
            stand::applyRunTargetSettings(spec);
        }
        catch (const sptk::Exception& e)
        {
            fprintf(stderr, "xmq_runner: %s\n", e.message().c_str());
            return 2;
        }
        return stand::runHeadless(spec);
    }

    if (dir.empty() && runFile.empty())
    {
        fprintf(stderr, "xmq_runner: use --run[-now] <run-file>, --view <run-dir>, or --edit\n");
        return 2;
    }

    // A run file no longer carries the broker or its version, so a run started on opening has to
    // pass through the setup dialog exactly as one started with F5 does.
    return monitorRun(dir, runFile, once, runNow, nullptr, nullptr, nullptr, true);
}

namespace {

int monitorRun(filesystem::path dir, const string& runFile, const bool once, const bool runNow,
               string* browserError, const string* brokerName, const string* brokerVersion,
               const bool askSetup, const stand::RunSpec* prepared)
{
    const auto fail = [browserError](const string& message)
    {
        if (browserError)
        {
            *browserError = message;
        }
        else
        {
            fprintf(stderr, "xmq_runner: %s\n", message.c_str());
        }
        return 2;
    };

    // A run file carries its own output directory and broker, so watching what it will do needs no
    // second set of arguments: the same file that starts the run says where to look.
    optional<stand::RunSpec> runSpec;
    if (prepared != nullptr)
    {
        // Confirmed in the setup dialog before this screen opened: the values the person chose are
        // the run, and the dialog must not be put in front of them a second time.
        runSpec = *prepared;
        if (!runSpec->out.empty())
        {
            dir = runSpec->out;
        }
        else
        {
            dir.clear();
        }
    }
    else if (!runFile.empty())
    {
        stand::RunSpec spec;
        if (!stand::fromScript(runFile, spec))
        {
            return fail("cannot read " + runFile);
        }
        if (spec.out.empty())
        {
            // A run file no longer pins its output directory: the start stamps it. The screen takes
            // the path from the run it started, so there is nothing to resolve here.
            dir.clear();
        }
        else
        {
            dir = spec.out;
        }
        runSpec = spec;
    }

    error_code dirError;
    if (!dir.empty() && !filesystem::is_directory(dir, dirError))
    {
        // Before a run there is nothing there yet, and that is exactly the moment one is started.
        if (runSpec)
        {
            filesystem::create_directories(dir, dirError);
            if (dirError)
            {
                return fail("cannot create " + dir.string() + ": " + dirError.message());
            }
        }
        if (!filesystem::is_directory(dir, dirError))
        {
            // The usual reason: the directory a run writes into does not exist until the run
            // starts, and the way to start one from here is --run, not a path that is not there.
            return fail(dir.string() + " is not an accessible run directory."
                        "\n               To start and watch a run: xmq_runner --run-now <run-file>");
        }
    }

    BrokerWatch watch;
    if (runSpec && !runSpec->server.empty())
    {
        watch.start(runSpec->server, runSpec->broker, runSpec->sshUser);
    }

    optional<stand::RunControl> control;
    if (runSpec)
    {
        control.emplace(*runSpec);
        if (brokerName && !brokerName->empty())
        {
            runSpec->broker = *brokerName;
        }
        if (brokerVersion && !brokerVersion->empty())
        {
            runSpec->version = *brokerVersion;
        }
        control->setOverrides(brokerName ? *brokerName : string {},
                              brokerVersion ? *brokerVersion : string {});
        if (runNow && control->canStart())
        {
            // The screen asks for the interface and the restart policy before every run started
            // from the file list, not only from the run screen: a run file says what to measure,
            // and these two say what with. A cancel there means the person changed their mind
            // about the run, so it returns to the list they started from rather than opening the
            // screen that watches a run which is not going to happen.
            if (!askSetup || confirmRunSetup(*runSpec))
            {
                control.emplace(*runSpec);
                // What the setup screen asked for is what the record must say, whatever the run
                // file still carries: these are appended last and win in stand_run.
                control->setOverrides(runSpec->broker, runSpec->version);
                // The setup screen may have named a different broker than the run file carried;
                // watch the process that run will actually measure.
                watch.start(runSpec->server, runSpec->broker, runSpec->sshUser);
                control->start();
            }
            else if (askSetup)
            {
                return 0;
            }
        }
    }

    if (once)
    {
        // Two samples, so the CPU figure is a rate rather than a zero from having no previous one.
        sampleHostLoad();
        watch.refresh();
        this_thread::sleep_for(chrono::milliseconds(600));
        watch.refresh();
        const auto logDir = control && !control->state().monitorDir.empty()
                                ? filesystem::path(control->state().monitorDir)
                                : dir;
        const auto live = control ? control->liveSnapshot() : stand::ManagedRun::Snapshot {};
        auto report = buildReport(logDir, logDir, {}, control.has_value(),
                                  control && control->state().phase == stand::RunPhase::Running,
                                  runSpec ? scenarioNamesOf(*runSpec) : vector<string> {},
                                  control ? &live : nullptr);
        report.broker = watch.load();
        printOnce(report);
        if (control)
        {
            printOperator(&*control, Pending {});
        }
        return 0;
    }

    // Raw keys and a restored terminal, the same machinery the form uses: without it every action
    // key would need Enter after it, which is not what a key means on a screen like this.
    tui::Terminal terminal;
    tui::Frame    frame;
    const bool    interactive = tui::Terminal::available();

    sampleHostLoad();
    Pending pending;
    size_t  chosen {static_cast<size_t>(-1)}; // -1: follow the test that is running
    long    scrollBack {0};
    // A managed screen (a run file was given) watches a run, not a results directory: its table
    // starts empty and fills with what this run measures, so a previous run's intervals in the
    // same directory are not shown as if they were current. A bare `--view <dir>` keeps showing
    // what is in the directory - inspecting published results is what it is for.
    bool managedRunStarted = control && control->state().phase == stand::RunPhase::Running;
    bool exitAfterStop = false;
    auto managedRunSince = chrono::system_clock::now();
    if (managedRunStarted)
    {
        managedRunSince -= chrono::seconds(control->state().elapsedSec);
    }
    while (tui::Terminal::terminateFlag() == 0)
    {
        if (control)
        {
            control->poll();
            if (exitAfterStop && control->state().phase != stand::RunPhase::Running)
            {
                break;
            }
            if (control->state().phase == stand::RunPhase::Running && !managedRunStarted)
            {
                managedRunStarted = true;
                managedRunSince = chrono::system_clock::now() - chrono::seconds(control->state().elapsedSec);
            }
        }
        watch.refresh();

        const auto logDir = control && !control->state().monitorDir.empty()
                                ? filesystem::path(control->state().monitorDir)
                                : dir;
        const auto live = control ? control->liveSnapshot() : stand::ManagedRun::Snapshot {};
        auto report = buildReport(logDir, logDir,
                                  control ? managedRunSince : chrono::system_clock::time_point {},
                                  control.has_value(), managedRunStarted,
                                  runSpec ? scenarioNamesOf(*runSpec) : vector<string> {},
                                  control ? &live : nullptr);
        report.broker = watch.load();

        if (interactive)
        {
            // Redraw before reading, then act on the key: the screen shows the state the key was
            // pressed on rather than the one before the last tick.
            drawScreen(frame, report, dir, control ? &*control : nullptr, pending, terminal.width(), terminal.height(),
                       chosen, scrollBack);

            const auto press = terminal.readKey(1000);
            if (tui::Terminal::terminateFlag() != 0)
            {
                break;
            }
            if (terminal.takeResized() || press.key == tui::Key::None)
            {
                continue;
            }
            if (press.key == tui::Key::F9)
            {
                showAbout(frame, terminal);
                continue;
            }
            if (pending.kind != Pending::Kind::None)
            {
                if (press.key == tui::Key::Left || press.key == tui::Key::Right ||
                    press.key == tui::Key::Tab || press.key == tui::Key::BackTab)
                {
                    pending.yesSelected = !pending.yesSelected;
                    continue;
                }
                const bool yes = press.key == tui::Key::Enter
                                     ? pending.yesSelected
                                     : press.key == tui::Key::Character &&
                                           (press.text == "y" || press.text == "Y");
                const bool no = press.key == tui::Key::Escape ||
                                 (press.key == tui::Key::Character &&
                                  (press.text == "n" || press.text == "N" ||
                                   press.text == "c" || press.text == "C")) ||
                                (press.key == tui::Key::Enter && !pending.yesSelected);
                if (yes)
                {
                    if (pending.kind == Pending::Kind::Start && control && control->canStart())
                    {
                        // The interface and the restart policy are asked for here, every time: a
                        // run started against the wrong interface records zero bound addresses and
                        // looks like a slow broker, and a run that does not restart the broker is
                        // not the instrument the published files were taken with.
                        if (runSpec && confirmRunSetup(*runSpec, &terminal, &frame))
                        {
                            control.emplace(*runSpec);
                            control->setOverrides(runSpec->broker, runSpec->version);
                            watch.start(runSpec->server, runSpec->broker, runSpec->sshUser);
                            control->start();
                        }
                        if (control->state().phase == stand::RunPhase::Running)
                        {
                            managedRunStarted = true;
                            managedRunSince = chrono::system_clock::now();
                        }
                    }
                    else if (pending.kind == Pending::Kind::Stop && control && control->canStop())
                    {
                        control->stop();
                    }
                    else if (pending.kind == Pending::Kind::File && control && control->canFile())
                    {
                        control->file();
                    }
                    else if (pending.kind == Pending::Kind::Exit && control && control->canStop())
                    {
                        control->stop();
                        exitAfterStop = true;
                    }
                }
                if (yes || no)
                {
                    pending.kind = Pending::Kind::None;
                }
                continue;
            }
            if (press.key == tui::Key::Escape ||
                (press.key == tui::Key::Character && (press.text == "q" || press.text == "Q")))
            {
                if (control && control->canStop())
                {
                    pending.kind = Pending::Kind::Exit;
                    pending.yesSelected = true;
                    continue;
                }
                break;
            }
            // Arrows belong to the table: which test, and how far back in it.
            switch (press.key)
            {
                case tui::Key::Left:
                case tui::Key::Right:
                {
                    pending.kind = Pending::Kind::None;
                    if (report.scenarios.empty())
                    {
                        break;
                    }
                    const auto current = shownScenario(report, chosen);
                    const auto count = report.scenarios.size();
                    chosen = press.key == tui::Key::Right
                                 ? (current + 1) % count
                                 : (current + count - 1) % count;
                    scrollBack = 0;
                    break;
                }
                case tui::Key::Up:
                    pending.kind = Pending::Kind::None;
                    scrollBack += 1;
                    break;
                case tui::Key::Down:
                    pending.kind = Pending::Kind::None;
                    scrollBack = max(0L, scrollBack - 1);
                    break;
                case tui::Key::PageUp:
                    pending.kind = Pending::Kind::None;
                    scrollBack += 10;
                    break;
                case tui::Key::PageDown:
                    pending.kind = Pending::Kind::None;
                    scrollBack = max(0L, scrollBack - 10);
                    break;
                case tui::Key::Home:
                    pending.kind = Pending::Kind::None;
                    scrollBack = numeric_limits<long>::max() / 2;
                    break;
                case tui::Key::End:
                    pending.kind = Pending::Kind::None;
                    scrollBack = 0;
                    break;
                default:
                    break;
            }
            const auto confirmAction = [&](const Pending::Kind kind)
            {
                if (control.has_value())
                {
                    pending.kind = kind;
                    pending.yesSelected = true;
                }
            };
            if (press.key == tui::Key::F2 && control && control->canFile())
            {
                confirmAction(Pending::Kind::File);
                continue;
            }
            if (press.key == tui::Key::F5 && control && control->canStart())
            {
                confirmAction(Pending::Kind::Start);
                continue;
            }
            if (press.key == tui::Key::F8 && control && control->canStop())
            {
                confirmAction(Pending::Kind::Stop);
                continue;
            }
            if (press.key == tui::Key::F10)
            {
                if (control && control->canStop())
                {
                    confirmAction(Pending::Kind::Exit);
                }
                else
                {
                    break;
                }
                continue;
            }
            if (press.key != tui::Key::Character)
            {
                continue;
            }

            pending.kind = Pending::Kind::None;
            if (!control)
            {
                continue;
            }
            if (press.text == "s" && control->canStart())
            {
                pending.kind = Pending::Kind::Start;
                pending.yesSelected = true;
            }
            else if (press.text == "x" && control->canStop())
            {
                pending.kind = Pending::Kind::Stop;
                pending.yesSelected = true;
            }
            else if (press.text == "f" && control->canFile())
            {
                pending.kind = Pending::Kind::File;
                pending.yesSelected = true;
            }
            continue;
        }

        drawScreen(frame, report, dir, control ? &*control : nullptr, pending, terminal.width(), terminal.height(),
                   chosen, scrollBack);
        this_thread::sleep_for(chrono::seconds(1));
    }
    printf("\033[2J\033[H");
    return 0;
}

struct RunEntry
{
    filesystem::path path;
    filesystem::file_time_type modified;
};

string screenText(string text)
{
    for (auto& ch: text)
    {
        if (static_cast<unsigned char>(ch) < 32 || ch == 127)
        {
            ch = '?';
        }
    }
    return text;
}

string modifiedDate(const filesystem::file_time_type modified)
{
    if (modified == filesystem::file_time_type::min())
    {
        return {};
    }
    const auto time = chrono::system_clock::to_time_t(chrono::file_clock::to_sys(modified));
    tm local {};
    char date[17] {};
    if (localtime_r(&time, &local))
    {
        strftime(date, sizeof(date), "%Y-%m-%d %H:%M", &local);
    }
    return date;
}

int showComparisonTable(const vector<ComparisonRow>& rows, const string& firstLabel,
                        const string& secondLabel, const string& problem)
{
    if (!tui::Terminal::available())
    {
        printf("Comparison: %s -> %s\n", firstLabel.c_str(), secondLabel.c_str());
        array<int, 6> widths {4, tui::columnsOf(baselineHeader(firstLabel)) + 1, 4, 4, 4, 4};
        for (const auto& row: rows)
        {
            const auto cells = comparisonCells(row);
            for (size_t i = 0; i < widths.size(); ++i)
            {
                widths[i] = max(widths[i], tui::columnsOf(cells[i]) + 1);
            }
        }
        const auto printRow = [&widths](const array<string, 6>& cells)
        {
            string line = "  ";
            for (size_t i = 0; i < cells.size(); ++i)
            {
                line += cells[i];
                line += string(static_cast<size_t>(max(0, widths[i] - tui::columnsOf(cells[i]))), ' ');
                line += ' ';
            }
            printf("%s\n", line.c_str());
        };
        printRow({"Test", baselineHeader(firstLabel), "avg", "p50", "p90", "p99"});
        for (const auto& row: rows)
        {
            // The same table the screen shows, so a log read later says what the screen said.
            printRow(comparisonCells(row));
        }
        if (!problem.empty())
        {
            printf("  %s\n", problem.c_str());
        }
        return 0;
    }

    tui::Terminal terminal;
    tui::Frame frame;
    size_t chosen = 0;
    while (tui::Terminal::terminateFlag() == 0)
    {
        drawComparison(frame, rows, firstLabel, secondLabel, chosen, terminal.width(), terminal.height());
        const auto key = terminal.readKey(200).key;
        if (key == tui::Key::F9)
        {
            showAbout(frame, terminal);
            continue;
        }
        if (key == tui::Key::F10 || key == tui::Key::Escape)
        {
            break;
        }
        if (terminal.takeResized())
        {
            continue;
        }
        if (key == tui::Key::Up && chosen > 0)
        {
            --chosen;
        }
        else if (key == tui::Key::Down && chosen + 1 < rows.size())
        {
            ++chosen;
        }
    }
    printf("\033[2J\033[H");
    return 0;
}

int showComparison(const string& first, const string& second)
{
    string     problem, firstLabel, secondLabel;
    const auto rows = compareVersions(first, second, firstLabel, secondLabel, problem);
    if (firstLabel.empty() || secondLabel.empty())
    {
        fprintf(stderr, "xmq_runner: %s\n", problem.c_str());
        return 2;
    }
    return showComparisonTable(rows, firstLabel, secondLabel, problem);
}

int showResultComparison(const stand::ResultInfo& first, const stand::ResultInfo& second)
{
    // An AWS set and a home-stand set are different instruments; the chooser only offers results
    // from the same environment, and the headings say which one each side came from.
    string problem;
    const auto rows = compareDirectories(first.path, second.path, first.label(), second.label(), problem);
    return showComparisonTable(rows, first.env + " " + first.label(), second.env + " " + second.label(), problem);
}

int showView(const stand::ResultInfo& info);

/// One filed result table, parsed for the View screen: the header fields, the interval table
/// (columns may vary between files - older ones carry RSS, newer ones carry per-interval
/// percentiles), the Average/Median summary rows, and the whole-run Percentiles section.
struct ViewData
{
    string                 host;
    string                 server;   ///< Older result files name the broker in "Server:", not "Host:".
    string                 client;
    string                 date;
    string                 testName;
    vector<string>         columns;
    vector<vector<string>> rows;
    vector<vector<string>> summaryRows;
    vector<pair<string, string>> percentiles;
};

/// The table lines of a result file are separated by plain spaces; a row is an interval line,
/// recognised by its first column ("Nms").
vector<string> splitTokens(const string& line)
{
    vector<string> tokens;
    size_t         at = 0;
    while (at < line.size())
    {
        while (at < line.size() && line[at] == ' ')
        {
            ++at;
        }
        if (at >= line.size())
        {
            break;
        }
        const auto from = at;
        while (at < line.size() && line[at] != ' ')
        {
            ++at;
        }
        tokens.push_back(line.substr(from, at - from));
    }
    return tokens;
}

/// The table body rows that fit on a screen of `height`: everything below the header lines,
/// leaving room for the Percentiles section and, when the table does not fit, its hint line.
size_t viewTableRows(const int height, const ViewData& data)
{
    const auto pctlRows = data.percentiles.empty() ? 0 : 1 + static_cast<int>((data.percentiles.size() + 1) / 2);
    auto       avail = height - 7 - pctlRows;
    if (avail < 1)
    {
        avail = 1;
    }
    const auto totalRows = data.rows.size() + data.summaryRows.size();
    if (totalRows > static_cast<size_t>(avail))
    {
        --avail;
    }
    if (avail < 1)
    {
        avail = 1;
    }
    return static_cast<size_t>(avail);
}

/// The RSS cell is written as "<number> Mb": one column, but two whitespace-separated tokens. Fold
/// the unit back into the number, so a split row keeps one cell per column and nothing after it
/// shifts left into the CPU column.
void foldRssUnit(vector<string>& cells)
{
    for (size_t i = 1; i < cells.size(); ++i)
    {
        if (cells[i] == "Mb")
        {
            cells[i - 1] += " Mb";
            cells.erase(cells.begin() + static_cast<long>(i));
            return;
        }
    }
}

ViewData parseViewData(const string& fileName, const vector<string>& lines)
{
    ViewData data;
    data.testName = fileName;
    if (!data.testName.empty() && data.testName.size() > 4 && data.testName.ends_with(".txt"))
    {
        data.testName = data.testName.substr(0, data.testName.size() - 4);
    }
    bool serverHeaderSeen = false;
    for (const auto& line: lines)
    {
        const auto tokens = splitTokens(line);
        if (tokens.empty())
        {
            continue;
        }
        // The header lines carry their value as the whole rest of the line, not just the first
        // word: the Host line names the host and the broker build that answered on it.
        const auto headerValue = [&](const string& label)
        {
            const auto at = line.find(label);
            if (at != string::npos)
            {
                string value = line.substr(at + label.size());
                while (!value.empty() && (value.front() == ' ' || value.front() == '\t'))
                {
                    value.erase(0, 1);
                }
                return value;
            }
            return string();
        };
        if (tokens[0] == "Host:")
        {
            data.host = headerValue("Host:");
        }
        else if (tokens[0] == "Server:")
        {
            // The first Server: line in the file is the header's host description (or the broker
            // name in the newer files, which carry a separate Host: line). Each later one opens a
            // broker section: start a fresh table, or the rows of several brokers mix.
            if (!serverHeaderSeen)
            {
                serverHeaderSeen = true;
                data.server = headerValue("Server:");
            }
            else
            {
                data.columns.clear();
                data.rows.clear();
                data.summaryRows.clear();
                data.percentiles.clear();
            }
        }
        else if (tokens[0] == "Client:")
        {
            data.client = headerValue("Client:");
        }
        else if (tokens[0] == "Date:")
        {
            data.date = headerValue("Date:");
        }
        else if (tokens[0] == "Interval" && tokens.size() > 1 && tokens[1] == "Count")
        {
            data.columns = tokens;
        }
        else if (tokens[0].ends_with("ms"))
        {
            // An interval row. Older tables carry fewer columns than the header (an RSS column
            // that was not sampled), so the row is taken as-is and the missing cells stay blank.
            // The RSS unit is folded back so the CPU value after it stays in its own column.
            auto row = tokens;
            foldRssUnit(row);
            data.rows.push_back(std::move(row));
        }
        else if (tokens[0] == "Total" && tokens.size() > 1 && isdigit(static_cast<unsigned char>(tokens[1][0])))
        {
            // The count on a row of its own, above Average. Every middle column is blank and only
            // the count and the trailing RSS and CPU carry values, so a whitespace split collapses
            // those blanks and pulls RSS and CPU left under Latency and Rate/s. Rebuild the row to
            // the table's own width, with RSS and CPU in the last two columns.
            vector<string> row(data.columns.size(), "");
            if (!row.empty())
            {
                row[0] = tokens[0];
            }
            if (row.size() > 1)
            {
                row[1] = tokens[1];
            }
            vector<string> tail(tokens.begin() + 2, tokens.end());
            foldRssUnit(tail);
            if (row.size() >= 3 && !tail.empty())
            {
                if (tail.size() >= 2)
                {
                    row[row.size() - 2] = tail[tail.size() - 2];
                }
                row[row.size() - 1] = tail.back();
            }
            data.summaryRows.push_back(std::move(row));
        }
        else if (tokens[0] == "Average")
        {
            // Average leaves the Count column blank and fills Latency, Rate/s and the
            // percentiles; a whitespace split loses the blank, so it is restored here to keep
            // every value under its heading. Tables from before the Total row carried the count
            // in that cell instead, and are still read as they are.
            vector<string> row {tokens[0]};
            const auto latencyFirst = tokens.size() > 1 && tokens[1].size() > 2 && tokens[1].ends_with("us");
            if (latencyFirst)
            {
                row.push_back("");
            }
            row.insert(row.end(), tokens.begin() + 1, tokens.end());
            foldRssUnit(row);
            data.summaryRows.push_back(row);
        }
        else if (tokens[0] == "p50" || tokens[0] == "Median")
        {
            // The p50 line leaves the Count column blank in the file, so the value sits under
            // Latency; a whitespace split loses that, so the blank is restored here. A token after
            // the value (an RSS reading in the older files) goes to the table's last column.
            vector<string> row {tokens[0], ""};
            if (tokens.size() > 1)
            {
                row.push_back(tokens[1]);
            }
            for (size_t i = 2; i < tokens.size(); ++i)
            {
                while (row.size() + 1 < data.columns.size())
                {
                    row.push_back("");
                }
                row.push_back(tokens[i]);
            }
            data.summaryRows.push_back(row);
        }
        else if (tokens[0].starts_with("p") && tokens[0].find_first_of("0123456789") != string::npos &&
                 tokens.size() >= 2)
        {
            data.percentiles.emplace_back(tokens[0], tokens[1]);
        }
    }
    return data;
}

void drawView(tui::Frame& frame, const stand::ResultInfo& info, const ViewData& data,
              const string& fileName, const size_t fileIndex, const size_t fileCount, size_t cursor,
              const int width, const int height)
{
    frame.resize(width, height);
    frame.clear(theme::desktop);
    if (width < 8 || height < 8)
    {
        frame.flush();
        return;
    }
    const auto inner = width - 2;
    // Title: the test name in white on the blue desktop, with the file position.
    const auto title = " view " + info.label() + " · " + data.testName + " (" + to_string(fileIndex + 1) +
                       "/" + to_string(fileCount) + ")";
    frame.put(1, 2, theme::desktopStrong, clipTo(title, width - 3));
    // Host / Client / Date: grey text on the blue desktop, the three rows directly above the
    // table's header. Older result files have no Host: line; their first Server: line is the host
    // description, so it stands in.
    const auto host = data.host.empty() ? data.server : data.host;
    frame.put(3, 2, theme::desktop, "Host:   " + clipTo(host, inner - 8));
    frame.put(4, 2, theme::desktop, "Client: " + clipTo(data.client, inner - 9));
    frame.put(5, 2, theme::desktop, "Date:   " + clipTo(data.date, inner - 8));
    if (data.columns.empty())
    {
        frame.put(6, 2, theme::warningDesktop, clipTo("No interval table in this file", inner - 2));
        frame.put(height, 1, theme::status, string(static_cast<size_t>(width), ' '));
        tui::putMarked(frame, height, 2, theme::status, theme::statusKey,
                       "~↑/↓~ move   ~PgUp/PgDn~ page   ~←/→~ file   ~F9~ About   ~F10~ Back");
        frame.flush();
        return;
    }
    // The interval table: its columns may vary between files (older tables carry RSS, newer ones
    // carry per-interval percentiles), so the widths are measured from the content, not fixed.
    // The header sits on row 6, the Host/Client/Date lines on the three rows directly above it.
    const auto bodyTop = 7;
    // The percentile block takes the label line, a blank line, and one line per pair of values.
    const auto pctlRows = data.percentiles.empty() ? 0 : 2 + static_cast<int>((data.percentiles.size() + 1) / 2);
    auto       avail = height - 7 - pctlRows;
    if (avail < 1)
    {
        avail = 1;
    }
    const auto totalRows = static_cast<size_t>(data.rows.size() + data.summaryRows.size());
    bool       needHint = totalRows > static_cast<size_t>(avail);
    if (needHint)
    {
        --avail;
    }
    if (avail < 1)
    {
        avail = 1;
    }
    cursor = min(cursor, totalRows == 0 ? size_t(0) : totalRows - 1);
    const auto rowStart = cursor + 1 > static_cast<size_t>(avail) ? cursor + 1 - avail : 0;
    // Table column widths, measured from the content (the columns may vary between files: older
    // tables carry RSS, newer ones carry per-interval percentiles), capped so the table fits.
    vector<size_t> colWidths(data.columns.size());
    for (size_t c = 0; c < data.columns.size(); ++c)
    {
        colWidths[c] = static_cast<size_t>(tui::Terminal::displayWidth(data.columns[c]));
        for (const auto& row: data.rows)
        {
            if (c < row.size())
            {
                colWidths[c] = max(colWidths[c], static_cast<size_t>(tui::Terminal::displayWidth(row[c])));
            }
        }
        for (const auto& row: data.summaryRows)
        {
            if (c < row.size())
            {
                colWidths[c] = max(colWidths[c], static_cast<size_t>(tui::Terminal::displayWidth(row[c])));
            }
        }
        colWidths[c] = min(colWidths[c], static_cast<size_t>(12));
    }
    // The last column is the scrollbar's, as in the run watcher: the table body stops one column
    // short of the right edge, so a row's numbers are never hidden under the thumb.
    const auto tableWidth = width - 3;
    // A row is one surface, as in the run files list: the spaces between columns carry the row's
    // own colour, not a strip of the blue desktop. The first column (the interval) is left-aligned;
    // the numbers are right-aligned, the way the run watcher's interval table reads.
    const auto drawTableRow = [&](const int row, const vector<string>& cells, const char* color)
    {
        string text = " " + left2(cells.empty() ? string() : cells[0], colWidths[0]);
        for (size_t c = 1; c < data.columns.size(); ++c)
        {
            text += " " + right2(c < cells.size() ? cells[c] : string(), colWidths[c]);
        }
        frame.put(row, 2, color, padded(text, tableWidth));
    };
    // Table header, row 6: black on cyan, as in the run files list.
    drawTableRow(6, data.columns, theme::header);
    // Table body, scrolling: black on light grey, as in the run files list; the row the cursor is
    // on, white on dark grey. The Average/Median summary rows read as a footer, in the header
    // colour, the way the run watcher's summary does.
    auto allRows = data.rows;
    for (const auto& row: data.summaryRows)
    {
        allRows.push_back(row);
    }
    for (int i = 0; i < avail; ++i)
    {
        const auto index = rowStart + static_cast<size_t>(i);
        if (index >= allRows.size())
        {
            break;
        }
        const auto isSummary = index >= data.rows.size();
        const auto color = index == cursor ? theme::fileListSelected : isSummary ? theme::header : theme::fileList;
        drawTableRow(bodyTop + i, allRows[index], color);
    }
    if (needHint)
    {
        // The window follows the cursor: when the cursor has walked down, the hidden rows are
        // above it; when it is at the top, they are below.
        const auto hidden = rowStart > 0 ? rowStart : totalRows - rowStart - static_cast<size_t>(avail);
        frame.put(bodyTop + avail, 2, theme::desktop,
                  clipTo("  ... " + to_string(hidden) + (rowStart > 0 ? " earlier row(s), PgUp" : " more row(s), PgDn"),
                         inner));
    }
    // Scrollbar on the right edge when the table does not fit.
    if (totalRows > static_cast<size_t>(avail))
    {
        const auto thumbSize = max<size_t>(1, static_cast<size_t>(avail) * avail / totalRows);
        const auto lastStart = totalRows - avail;
        const auto thumbStart = rowStart * (avail - thumbSize) / lastStart;
        for (size_t i = 0; i < static_cast<size_t>(avail); ++i)
        {
            const bool inThumb = i >= thumbStart && i < thumbStart + thumbSize;
            frame.put(bodyTop + static_cast<int>(i), width - 1, theme::scroll, inThumb ? "█" : "░");
        }
    }
    // The percentile values, directly under the last drawn table row: a blank row, then one row
    // per pair of values, as the file lists them (p50, p90, ...). They follow the table, not the
    // bottom of the window, so a short table leaves no blue gap between them.
    if (!data.percentiles.empty())
    {
        const auto drawn = min<size_t>(static_cast<size_t>(avail), totalRows - rowStart);
        const auto pctlTop = bodyTop + static_cast<int>(drawn) + 1;
        frame.put(pctlTop, 2, theme::desktopStrong, clipTo("Latency percentiles:", inner));
        for (size_t i = 0; i < data.percentiles.size(); i += 2)
        {
            string text = "  ";
            for (size_t k = i; k < min(i + 2, data.percentiles.size()); ++k)
            {
                text += data.percentiles[k].first + " " + right2(data.percentiles[k].second, 10) + "   ";
            }
            frame.put(pctlTop + 1 + static_cast<int>(i / 2), 2, theme::desktop, clipTo(text, inner));
        }
    }
    // Status bar.
    frame.put(height, 1, theme::status, string(static_cast<size_t>(width), ' '));
    tui::putMarked(frame, height, 2, theme::status, theme::statusKey,
                   "~↑/↓~ move   ~PgUp/PgDn~ page   ~←/→~ file   ~F9~ About   ~F10~ Back");
    frame.flush();
}

vector<string> readFileLines(const filesystem::path& file)
{
    vector<string> lines;
    ifstream       in(file, std::ios::binary);
    if (!in.is_open())
    {
        return lines;
    }
    string line;
    while (std::getline(in, line))
    {
        if (!line.empty() && line.back() == '\r')
        {
            line.pop_back();
        }
        lines.push_back(std::move(line));
    }
    return lines;
}

/// Pages through the test tables of one filed result set. Returns 1 when the set holds no tables,
/// so the caller can say so on its own status line instead of closing a screen to nothing.
int showView(const stand::ResultInfo& info)
{
    // Collect the test files to page through, in a stable order.
    error_code     scanError;
    vector<string> names;
    for (filesystem::directory_iterator it(info.path, scanError), end; !scanError && it != end; it.increment(scanError))
    {
        error_code fe;
        if (it->is_regular_file(fe) && it->path().extension() == ".txt")
        {
            names.push_back(it->path().filename().string());
        }
    }
    sort(names.begin(), names.end());
    if (names.empty())
    {
        return 1;
    }

    tui::Terminal terminal;
    tui::Frame    frame;
    size_t        fileIndex = 0;
    size_t        cursor = 0;
    ViewData      data;
    while (tui::Terminal::terminateFlag() == 0)
    {
        data = parseViewData(names[fileIndex], readFileLines(info.path / names[fileIndex]));
        // The cursor is over the table's rows, not the file's lines. Clamp before drawing, as the
        // lists do: a cursor left past the last row would make the arrow keys look dead for as
        // many presses as it overshot.
        const auto rows = viewTableRows(terminal.height(), data);
        const auto totalRows = data.rows.size() + data.summaryRows.size();
        cursor = totalRows == 0 ? 0 : min(cursor, totalRows - 1);
        drawView(frame, info, data, names[fileIndex], fileIndex, names.size(), cursor,
                 terminal.width(), terminal.height());
        const auto press = terminal.readKey(200);
        if (tui::Terminal::terminateFlag() != 0)
        {
            break;
        }
        if (terminal.takeResized())
        {
            continue;
        }
        const auto key = press.key;
        if (key == tui::Key::F9)
        {
            showAbout(frame, terminal);
            continue;
        }
        if (key == tui::Key::F10 || key == tui::Key::Escape)
        {
            break;
        }
        if (key == tui::Key::Up)
        {
            if (cursor > 0)
            {
                --cursor;
            }
        }
        else if (key == tui::Key::Down)
        {
            if (cursor + 1 < totalRows)
            {
                ++cursor;
            }
        }
        else if (key == tui::Key::PageUp)
        {
            cursor = cursor > rows ? cursor - rows : 0;
        }
        else if (key == tui::Key::PageDown)
        {
            // One page of table rows, not a fixed ten lines: the screen decides how many fit.
            cursor += rows;
            if (cursor >= totalRows)
            {
                cursor = totalRows == 0 ? 0 : totalRows - 1;
            }
        }
        else if (key == tui::Key::Left)
        {
            if (fileIndex > 0)
            {
                --fileIndex;
                cursor = 0;
            }
        }
        else if (key == tui::Key::Right)
        {
            if (fileIndex + 1 < names.size())
            {
                ++fileIndex;
                cursor = 0;
            }
        }
    }
    printf("\033[2J\033[H");
    return 0;
}

void drawResults(tui::Frame& frame, const vector<stand::ResultInfo>& results, const size_t chosen,
                 const int width, const int height, const string& message)
{
    frame.resize(width, height);
    frame.clear(theme::desktop);
    frame.put(1, 1, theme::status, string(static_cast<size_t>(width), ' '));
    frame.put(1, 2, theme::statusKey, runnerName() + "  Results");
    if (width < 8 || height < 8)
    {
        frame.flush();
        return;
    }
    const auto bottom = height - 1;
    string border;
    for (int i = 0; i < width - 2; ++i)
    {
        border += "═";
    }
    frame.put(2, 1, theme::frame, "╔" + border + "╗");
    for (int row = 3; row < bottom; ++row)
    {
        frame.put(row, 1, theme::frame, "║");
        frame.put(row, width, theme::frame, "║");
    }
    frame.put(bottom, 1, theme::frame, "╚" + border + "╝");
    frame.put(2, 3, theme::frameActive, clipTo(" Results ", width - 3));

    const auto nameWidth = max(8, width - 3 - (6 + 1 + 6 + 1 + 17 + 1));
    const array<int, 4> widths {nameWidth, 6, 6, 17};
    // A row is one surface, as in the run watcher's table: the space between columns has the row's
    // own colour, rather than a strip of the blue desktop left between separately drawn cells.
    const auto drawRow = [&](const int row, const array<string, 4>& cells, const char* color)
    {
        string text = " " + padded(cells[0], widths[0]);
        for (size_t i = 1; i < 4; ++i)
        {
            text += " " + padded(cells[i], widths[i]);
        }
        frame.put(row, 2, color, padded(text, width - 2));
    };
    drawRow(4, {"Result", "Env", "Tests", "Modified"}, theme::header);
    const auto room = static_cast<size_t>(max(0, height - 6));
    const auto rowsPerPage = room == 0 ? size_t {1} : room;
    const auto firstRow = min(chosen / rowsPerPage * rowsPerPage,
                              results.size() > room ? results.size() - room : size_t {0});
    for (size_t i = 0; i < room && firstRow + i < results.size(); ++i)
    {
        const auto& result = results[firstRow + i];
        drawRow(5 + static_cast<int>(i),
                {screenText(result.label()), result.env, to_string(result.tests), modifiedDate(result.modified)},
                firstRow + i == chosen ? theme::fileListSelected : theme::fileList);
    }
    if (results.empty())
    {
        frame.put(6, 3, theme::warningDesktop, clipTo("No filed results", width - 4));
    }
    frame.put(height, 1, theme::status, string(static_cast<size_t>(width), ' '));
    if (!message.empty())
    {
        // A notice takes the status row whole: drawn on top of the key hints it hid them, and the
        // hints are how this screen is used.
        frame.put(height, 2, theme::warning, clipTo(message, width - 3));
    }
    else
    {
        tui::putMarked(frame, height, 2, theme::status, theme::statusKey,
                       results.empty() ? "~↑/↓~ move   ~F9~ About   ~F10~ Back"
                                       : "~↑/↓~ move   ~PgUp/PgDn~ scroll   ~F3~ View   ~F6~ Compare   ~Del~ Delete   ~F9~ About   ~F10~ Back");
    }
}

/// The second half of F6: pick which result to compare the chosen row against. The same dialog the
/// run-file screen uses, with the base row fixed and the list restricted to its environment.
void drawResultChooser(tui::Frame& frame, const vector<const stand::ResultInfo*>& choices,
                       const size_t choice, const bool buttons, const stand::ResultInfo& base,
                       const string& message, const int width, const int height)
{
    int desiredWidth = max(64, 16 + tui::columnsOf(base.label()));
    for (const auto* result: choices)
    {
        desiredWidth = max(desiredWidth, 6 + tui::columnsOf(result->label()));
    }
    const auto boxWidth = min(desiredWidth, width - 3);
    const auto shown = min<size_t>(3, choices.size());
    tui::Dialog dialog(frame, width, height, boxWidth, min(height - 2, 10 + static_cast<int>(shown)),
                       " Compare to result ", {"Ok", "Cancel"});
    dialog.line(0, "Compare from: " + base.label());
    dialog.line(1, base.env + " results only");
    const auto rows = static_cast<size_t>(max(0, dialog.height() - 9));
    const auto rowsPerPage = max(size_t {1}, rows);
    const auto maxFirst = choices.size() > rows ? choices.size() - rows : 0;
    const auto firstRow = min(choice / rowsPerPage * rowsPerPage, maxFirst);
    const bool scrollable = rows > 0 && maxFirst > 0;
    const auto listWidth = dialog.width() - 2 - static_cast<int>(scrollable);
    for (size_t i = 0; i < rows && firstRow + i < choices.size(); ++i)
    {
        const auto color = !buttons && firstRow + i == choice ? theme::fileListSelected : theme::fileList;
        frame.put(dialog.top() + 4 + static_cast<int>(i), dialog.left() + 1, color,
                  padded(choices[firstRow + i]->label(), listWidth));
    }
    if (scrollable)
    {
        const auto thumbSize = max(size_t {1}, rows * rows / choices.size());
        const auto thumbStart = firstRow * (rows - thumbSize) / maxFirst;
        const auto column = dialog.left() + dialog.width() - 2;
        for (size_t i = 0; i < rows; ++i)
        {
            const bool inThumb = i >= thumbStart && i < thumbStart + thumbSize;
            frame.put(dialog.top() + 4 + static_cast<int>(i), column, theme::scroll, inThumb ? "█" : "░");
        }
    }
    dialog.drawButtons(buttons ? 1 : 0);
    if (!message.empty())
    {
        dialog.line(dialog.height() - 7, message, theme::warning);
    }
}

int showResults(const bool once)
{
    if (once || !tui::Terminal::available())
    {
        const auto results = stand::availableResults();
        // The name column is as wide as the longest name, so a broker called Longbroker-2.14.3-tls
        // cannot push the numbers out of line for the rows under it.
        size_t labelWidth = 6; // "Result"
        for (const auto& result: results)
        {
            labelWidth = max(labelWidth, result.label().size());
        }
        const auto name = static_cast<int>(labelWidth);
        printf("%-*s %-6s %6s  %s\n", name, "Result", "Env", "Tests", "Modified");
        for (const auto& result: results)
        {
            printf("%-*s %-6s %6zu  %s\n", name, result.label().c_str(), result.env.c_str(), result.tests,
                   modifiedDate(result.modified).c_str());
        }
        if (results.empty())
        {
            printf("No filed results under %s\n", stand::resultsBaseDirectory().string().c_str());
        }
        return 0;
    }

    size_t chosen {0};
    // Kept across passes: a screen that returns immediately (the view, when a set has no tables)
    // has no chance to draw its own message, so the next draw of this one carries it.
    string notice;
    while (tui::Terminal::terminateFlag() == 0)
    {
        // Read the filed results again on every pass: a comparison returns here, and a run may have
        // filed a new result while the screen was open.
        const auto results = stand::availableResults();
        if (chosen >= results.size())
        {
            chosen = results.empty() ? 0 : results.size() - 1;
        }
        bool  quit = false;
        bool  compare = false;
        bool  view = false;
        size_t other = 0;
        vector<const stand::ResultInfo*> choices;
        string message = notice;
        notice.clear();
        {
            // The comparison screen owns a terminal of its own; let this one go before entering it.
            tui::Terminal terminal;
            tui::Frame    frame;
            bool          choosing = false;
            size_t        choice = 0;
            bool          buttons = false;
            bool          deletePrompt = false;
            bool          okSelected = false;
            while (tui::Terminal::terminateFlag() == 0)
            {
                drawResults(frame, results, chosen, terminal.width(), terminal.height(), message);
                if (choosing && !choices.empty())
                {
                    drawResultChooser(frame, choices, choice, buttons, results[chosen], message,
                                      terminal.width(), terminal.height());
                }
                else if (deletePrompt && !results.empty())
                {
                    drawAlert(frame, terminal.width(), terminal.height(),
                              "Are you sure you want to delete " + screenText(results[chosen].label()) + "?",
                              okSelected, {"Ok", "Cancel"}, "Ok");
                }
                frame.flush();
                const auto press = terminal.readKey(200);
                if (tui::Terminal::terminateFlag() != 0)
                {
                    break;
                }
                if (terminal.takeResized())
                {
                    continue;
                }
                const auto key = press.key;
                if (deletePrompt)
                {
                    if (key == tui::Key::Escape || key == tui::Key::F10)
                    {
                        deletePrompt = false;
                        message.clear();
                    }
                    else if (key == tui::Key::Left || key == tui::Key::Right || key == tui::Key::Tab ||
                             key == tui::Key::BackTab)
                    {
                        okSelected = !okSelected;
                    }
                    else if (key == tui::Key::Enter)
                    {
                        if (okSelected)
                        {
                            const auto& result = results[chosen];
                            error_code removeError;
                            std::filesystem::remove_all(result.path, removeError);
                            // Leave the inner loop so the results are re-read on the next pass:
                            // the deleted row has to disappear from the list, not linger until the screen exits.
                            notice = removeError
                                     ? "Cannot delete " + result.label() + ": " + removeError.message()
                                     : "Deleted " + result.label();
                            deletePrompt = false;
                            break;
                        }
                        deletePrompt = false;
                    }
                    continue;
                }
                if (key == tui::Key::F9)
                {
                    showAbout(frame, terminal);
                    continue;
                }
                if (choosing)
                {
                    if (key == tui::Key::Escape || key == tui::Key::F10)
                    {
                        choosing = false;
                        message.clear();
                    }
                    else if (key == tui::Key::Up && !buttons && choice > 0)
                    {
                        --choice;
                    }
                    else if (key == tui::Key::Down && !buttons && choice + 1 < choices.size())
                    {
                        ++choice;
                    }
                    else if (key == tui::Key::Tab || key == tui::Key::Left || key == tui::Key::Right)
                    {
                        buttons = !buttons;
                    }
                    else if (key == tui::Key::Enter)
                    {
                        if (buttons)
                        {
                            choosing = false;
                        }
                        else
                        {
                            compare = true;
                            other = choice;
                            break;
                        }
                    }
                    continue;
                }
                if (key == tui::Key::F10 || key == tui::Key::Escape)
                {
                    quit = true;
                    break;
                }
                if (key == tui::Key::F3)
                {
                    if (results.empty())
                    {
                        message = "No filed results to view";
                        continue;
                    }
                    view = true;
                    break;
                }
                if (key == tui::Key::F6)
                {
                    if (results.empty())
                    {
                        message = "No filed results to compare";
                        continue;
                    }
                    // Home-stand and AWS numbers are different instruments: never compare across them.
                    choices.clear();
                    for (const auto& result: results)
                    {
                        if (result.env == results[chosen].env && result.path != results[chosen].path)
                        {
                            choices.push_back(&result);
                        }
                    }
                    if (choices.empty())
                    {
                        message = "No other " + results[chosen].env + " results to compare with " +
                                  results[chosen].label();
                        continue;
                    }
                    choosing = true;
                    choice = 0;
                    buttons = false;
                    message.clear();
                    continue;
                }
                if (key == tui::Key::Delete)
                {
                    if (results.empty())
                    {
                        message = "No filed results to delete";
                        continue;
                    }
                    deletePrompt = true;
                    okSelected = false;
                    message.clear();
                    continue;
                }
                const auto room = static_cast<size_t>(max(0, terminal.height() - 6));
                message.clear();
                switch (key)
                {
                    case tui::Key::Up: if (chosen > 0) --chosen; break;
                    case tui::Key::Down: if (chosen + 1 < results.size()) ++chosen; break;
                    case tui::Key::PageUp: chosen -= min(chosen, room); break;
                    case tui::Key::PageDown: if (!results.empty()) chosen = min(chosen + room, results.size() - 1); break;
                    case tui::Key::Home: chosen = 0; break;
                    case tui::Key::End: if (!results.empty()) chosen = results.size() - 1; break;
                    default: break;
                }
            }
        }
        if (tui::Terminal::terminateFlag() != 0 || quit)
        {
            break;
        }
        if (compare)
        {
            showResultComparison(results[chosen], *choices[other]);
        }
        if (view)
        {
            if (showView(results[chosen]) != 0)
            {
                // The view closes at once when the set holds no tables, so the reason lands here.
                notice = "No test tables in " + results[chosen].label();
            }
        }
    }
    printf("\033[2J\033[H");
    return 0;
}

int browseRuns(const string& initialStatus)
{
    if (!tui::Terminal::available())
    {
        fprintf(stderr, "xmq_runner: the run list needs a terminal; use --help for other modes\n");
        return 2;
    }

    filesystem::path selectedPath;
    string message = initialStatus;
    while (tui::Terminal::terminateFlag() == 0)
    {
        const auto dir = stand::runDirectory();
        vector<RunEntry> entries;
        error_code scanError;
        for (const auto& path: stand::availableRunFiles())
        {
            error_code error;
            const auto modified = filesystem::last_write_time(path, error);
            entries.push_back({path, error ? filesystem::file_time_type::min() : modified});
        }
        sort(entries.begin(), entries.end(), [](const RunEntry& a, const RunEntry& b)
        {
            return a.modified == b.modified ? a.path < b.path : a.modified > b.modified;
        });
        const auto selected = find_if(entries.begin(), entries.end(), [&](const RunEntry& entry)
        {
            return entry.path == selectedPath;
        });
        size_t index = selected == entries.end() ? 0 : static_cast<size_t>(selected - entries.begin());
        size_t first = 0;
        tui::Key action = tui::Key::None;
        tui::Key prompt = tui::Key::None;
        bool   yesSelected = false;
        string newName;
        size_t newNameCursor = 0;
        bool   newNameFocused = true;
        filesystem::path newPath;
        // A run confirmed in the dialog drawn over this list; monitorRun starts that one instead of
        // asking again, so F5 shows one screen and not two.
        optional<stand::RunSpec> prepared;
        {
            // The editor and monitor own their own terminals. Release this one before entering either.
            tui::Terminal terminal;
            tui::Frame frame;
            while (tui::Terminal::terminateFlag() == 0)
            {
                const auto width = terminal.width();
                const auto height = terminal.height();
                const auto rows = static_cast<size_t>(max(0, height - 7));
                if (rows > 0)
                {
                    if (index < first)
                    {
                        first = index;
                    }
                    else if (index - first >= rows)
                    {
                        first = index - rows + 1;
                    }
                }

                frame.resize(width, height);
                frame.clear(theme::desktop);
                frame.put(1, 1, theme::status, string(width, ' '));
                frame.put(1, 2, theme::statusKey, runnerName());
                if (width >= 8 && height >= 8)
                {
                    string line;
                    for (int col = 0; col < width - 2; ++col)
                    {
                        line += "═";
                    }
                    frame.put(2, 1, theme::frame, "╔" + line + "╗");
                    frame.put(2, 3, theme::frameActive, clipTo(" Run files ", width - 3));
                    for (int row = 3; row < height - 1; ++row)
                    {
                        frame.put(row, 1, theme::frame, "║");
                        frame.put(row, width, theme::frame, "║");
                    }
                    frame.put(height - 1, 1, theme::frame, "╚" + line + "╝");
                    frame.put(3, 3, theme::desktop, clipTo(screenText(dir.string()), width - 3));
                    frame.put(4, 2, theme::header, string(width - 2, ' '));
                    frame.put(4, 3, theme::header, clipTo("Run file", width - 3));
                    const bool showDate = width >= 44;
                    if (showDate)
                    {
                        frame.put(4, width - 17, theme::header, "Modified");
                    }
                    for (size_t i = 0; i < rows; ++i)
                    {
                        const auto row = 5 + static_cast<int>(i);
                        const bool hasEntry = first + i < entries.size();
                        const auto color = hasEntry && first + i == index ? theme::fileListSelected : theme::fileList;
                        frame.put(row, 2, color, string(width - 2, ' '));
                        if (!hasEntry)
                        {
                            continue;
                        }
                        const auto& entry = entries[first + i];
                        frame.put(row, 3, color, clipTo(screenText(entry.path.filename().string()),
                                                       width - (showDate ? 21 : 3)));
                        if (showDate)
                        {
                            frame.put(row, width - 17, color, modifiedDate(entry.modified));
                        }
                    }
                    const auto status = !message.empty() ? message :
                                        scanError ? "Cannot read run directory: " + scanError.message() :
                                        entries.empty() ? "No .run files" :
                                        to_string(index + 1) + " / " + to_string(entries.size());
                    frame.put(height - 2, 3, theme::desktop, clipTo(screenText(status), width - 3));
                }
                frame.put(height, 1, theme::status, string(width, ' '));
                tui::putMarked(frame, height, 2, theme::status, theme::statusKey, "~F3~ New");
                // F3/F8 need a selected file; F10 quits whatever is in the list, so it stays lit.
                tui::putMarked(frame, height, 10,
                               entries.empty() ? theme::statusDim : theme::status,
                               entries.empty() ? theme::statusDim : theme::statusKey,
                               "~F4~ Edit  ~F5~ Run  ~F6~ Settings  ~F7~ Results  ~F8~ Delete");
                tui::putMarked(frame, height, 63, theme::status, theme::statusKey, "~F9~ About");
                tui::putMarked(frame, height, 73, theme::status, theme::statusKey, "~F10~ Quit");
                int  caretRow = 1;
                int  caretColumn = 1;
                bool showCaret = false;
                if (prompt == tui::Key::F3)
                {
                    const bool framed = width >= 30 && height >= 9;
                    const auto boxWidth = framed ? min(58, width - 3) : width;
                    const auto boxHeight = message.empty() ? 8 : 9;
                    optional<tui::Dialog> dialog;
                    if (framed)
                    {
                        dialog.emplace(frame, width, height, boxWidth, boxHeight, " New run file ",
                                       vector<string> {"~E~dit", "Cancel"});
                    }
                    const auto contentLeft = framed ? dialog->contentLeft() : 1;
                    const auto contentTop = framed ? dialog->contentTop()
                                                   : max(1, (height - boxHeight) / 2 + 1);
                    const auto contentWidth = framed ? dialog->contentWidth() : boxWidth;
                    const auto room = max(0, contentWidth - 1);
                    string displayName = newName;
                    if (newNameFocused)
                    {
                        const auto cursorColumns = tui::Terminal::displayWidth(newName.substr(0, newNameCursor));
                        const auto start = max(0, cursorColumns - room);
                        int        columns = 0;
                        size_t     at = 0;
                        while (at < newName.size() && columns < start)
                        {
                            at += 1;
                            while (at < newName.size() && (static_cast<unsigned char>(newName[at]) & 0xC0) == 0x80)
                            {
                                ++at;
                            }
                            ++columns;
                        }
                        displayName = clipTo(newName.substr(at), room);
                        caretRow = contentTop + 1;
                        caretColumn = contentLeft + (cursorColumns - start);
                        showCaret = true;
                    }
                    else
                    {
                        while (tui::Terminal::displayWidth(displayName) > room)
                        {
                            displayName.erase(0, clipTo(displayName, 1).size());
                        }
                    }
                    if (framed)
                    {
                        dialog->line(0, "File name (.run.py)");
                        dialog->input(1, displayName, newNameFocused);
                        if (!message.empty())
                        {
                            dialog->line(2, message, theme::warning);
                        }
                        dialog->drawButtons(yesSelected ? 0 : 1);
                    }
                    else
                    {
                        frame.put(contentTop, contentLeft, theme::dialog,
                                  padded("File name (.run.py)", contentWidth));
                        const auto color = newNameFocused ? theme::inputActive : theme::input;
                        frame.put(contentTop + 1, contentLeft, color, string(contentWidth, ' '));
                        frame.put(contentTop + 1, contentLeft, color, displayName);
                        if (!message.empty())
                        {
                            frame.put(contentTop + 2, contentLeft, theme::warning, padded(message, contentWidth));
                        }
                        frame.put(contentTop + (message.empty() ? 2 : 3), contentLeft, theme::dialog,
                                  padded(yesSelected ? "[Edit]   Cancel" : " Edit   [Cancel]", contentWidth));
                    }
                }
                else if (prompt == tui::Key::F8)
                {
                    drawAlert(frame, width, height,
                              "Delete " + screenText(entries[index].path.filename().string()) + "?", yesSelected);
                }
                frame.flush();
                if (showCaret)
                {
                    terminal.moveTo(caretRow, caretColumn);
                    terminal.write("\033[?25h");
                }
                else
                {
                    terminal.write("\033[?25l");
                }

                const auto press = terminal.readKey(200);
                const auto key = press.key;
                if (tui::Terminal::terminateFlag() != 0)
                {
                    break;
                }
                if (key == tui::Key::F9)
                {
                    showAbout(frame, terminal);
                    continue;
                }
                if (prompt != tui::Key::None && (key == tui::Key::Escape || key == tui::Key::F10))
                {
                    prompt = tui::Key::None;
                    message.clear();
                    continue;
                }
                if (prompt == tui::Key::F8 &&
                    (key == tui::Key::Left || key == tui::Key::Right ||
                     key == tui::Key::Tab || key == tui::Key::BackTab))
                {
                    yesSelected = !yesSelected;
                    continue;
                }
                if (prompt == tui::Key::F3)
                {
                    if (key == tui::Key::Tab || key == tui::Key::BackTab)
                    {
                        newNameFocused = !newNameFocused;
                        if (newNameFocused)
                        {
                            yesSelected = true;
                            newNameCursor = min(newNameCursor, newName.size());
                        }
                        continue;
                    }
                    if (key == tui::Key::Enter)
                    {
                        if (!newNameFocused && !yesSelected)
                        {
                            prompt = tui::Key::None;
                            message.clear();
                            continue;
                        }
                        if (newName.find_first_not_of(' ') == string::npos || newName == "." || newName == ".." ||
                            newName.find_first_of("/\\") != string::npos || newName == ".run.py" || newName == ".run.sh")
                        {
                            message = "Enter a file name, not a path.";
                            continue;
                        }
                        const bool named = newName.ends_with(".run.py") || newName.ends_with(".run.sh");
                        newPath = dir / (named ? newName : newName + ".run.py");
                        error_code error;
                        const auto status = filesystem::symlink_status(newPath, error);
                        if (filesystem::exists(status))
                        {
                            message = "A file with that name already exists.";
                            continue;
                        }
                        if (error && error != errc::no_such_file_or_directory)
                        {
                            message = "Cannot check name: " + error.message();
                            continue;
                        }
                        action = tui::Key::F3;
                        break;
                    }
                    if (!newNameFocused)
                    {
                        if (key == tui::Key::Left || key == tui::Key::Right || press.text == " ")
                        {
                            yesSelected = !yesSelected;
                        }
                        continue;
                    }
                    if (key == tui::Key::Character && newName.size() + press.text.size() > 255)
                    {
                        continue;
                    }
                    if (tui::editText(press, newName, newNameCursor))
                    {
                        message.clear();
                    }
                    continue;
                }
                if (prompt == tui::Key::F8)
                {
                    if (press.text == "y" || press.text == "Y" || (key == tui::Key::Enter && yesSelected))
                    {
                        action = tui::Key::F8;
                        break;
                    }
                    else if (key == tui::Key::Enter || press.text == "n" || press.text == "N" ||
                             press.text == "c" || press.text == "C")
                    {
                        prompt = tui::Key::None;
                    }
                    continue;
                }
                if (key == tui::Key::F10)
                {
                    return 0;
                }
                if (key == tui::Key::F7)
                {
                    action = key;
                    break;
                }
                if (key == tui::Key::F3)
                {
                    prompt = key;
                    yesSelected = true;
                    newName.clear();
                    newNameCursor = 0;
                    newNameFocused = true;
                    message.clear();
                    continue;
                }
                if (entries.empty())
                {
                    continue;
                }
                switch (key)
                {
                    case tui::Key::Up: if (index > 0) --index; break;
                    case tui::Key::Down: index = min(index + 1, entries.size() - 1); break;
                    case tui::Key::PageUp: index -= min(index, rows); break;
                    case tui::Key::PageDown: index = min(index + rows, entries.size() - 1); break;
                    case tui::Key::Home: index = 0; break;
                    case tui::Key::End: index = entries.size() - 1; break;
                    case tui::Key::F4: action = key; break;
                    case tui::Key::F5:
                    {
                        stand::RunSpec spec;
                        if (!stand::fromScript(entries[index].path, spec))
                        {
                            message = "Cannot read " + entries[index].path.filename().string();
                            break;
                        }
                        // The setup dialog is drawn over this list, so the run file being started
                        // stays in view behind it.
                        if (!stand::confirmRunSetup(spec, &terminal, &frame))
                        {
                            message.clear();
                            break;
                        }
                        prepared = spec;
                        action = key;
                        break;
                    }
                    case tui::Key::F8: prompt = key; yesSelected = false; break;
                    case tui::Key::F6: action = key; break;
                    default: break;
                }
                if (action != tui::Key::None)
                {
                    break;
                }
            }
        }
        if (tui::Terminal::terminateFlag() != 0)
        {
            break;
        }
        if (!entries.empty())
        {
            selectedPath = entries[index].path;
        }
        message.clear();
        if (action == tui::Key::F7)
        {
            showResults(false);
        }
        else if (action == tui::Key::F6)
        {
            // Settings are reachable only from the main browse screen, never from a run screen;
            // the settings editor owns its own terminal, so this one is released first.
            if (stand::editServerSettings(false) == stand::SettingsAction::Saved)
            {
                message = "Saved " + stand::settingsPathText();
            }
        }
        else if (action == tui::Key::F3)
        {
            stand::RunSpec spec;
            spec.file = newPath;
            if (stand::editRunFile(spec, false, true) == stand::FormAction::Saved)
            {
                selectedPath = spec.file;
            }
        }
        else if (action == tui::Key::F8)
        {
            if (selectedPath.parent_path() != dir)
            {
                message = "Package run files cannot be deleted; edit one to save your own copy.";
            }
            else if (unlink(selectedPath.c_str()) != 0)
            {
                message = "Cannot delete " + selectedPath.filename().string() + ": " + strerror(errno);
            }
            else if (entries.size() > 1)
            {
                selectedPath = entries[index + 1 < entries.size() ? index + 1 : index - 1].path;
            }
        }
        else if (action == tui::Key::F4)
        {
            stand::RunSpec spec;
            if (!stand::fromScript(selectedPath, spec))
            {
                message = "Cannot read " + selectedPath.filename().string();
            }
            else
            {
                // A package run file is a template: editing it saves a user copy in
                // ~/.config/xmq/xmq_runner and never writes into the package directory.
                if (selectedPath.parent_path() != dir)
                {
                    spec.file = dir / selectedPath.filename();
                }
                if (stand::editRunFile(spec, false) == stand::FormAction::Saved)
                {
                    selectedPath = spec.file;
                }
            }
        }
        else
        {
            monitorRun({}, selectedPath.string(), false, action == tui::Key::F5, &message,
                       nullptr, nullptr, action == tui::Key::F5 && !prepared,
                       prepared ? &*prepared : nullptr);
        }
    }
    return 0;
}

} // namespace
