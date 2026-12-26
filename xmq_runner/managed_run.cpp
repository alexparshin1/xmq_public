/*
 * Run execution in the xmq_runner process: the scenario engine is the shared xmq_scn_worker
 * library and intervals arrive through its typed callback. Python helpers prepare the host and
 * file the finished record; they are never the data channel between engine and screen.
 */

#include "managed_run.h"

#include "ScenarioApi.h"
#include "ScenarioOutput.h"

#include <sptk5/Exception.h>
#include <sptk5/StreamLogEngine.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <mutex>
#include <optional>
#include <queue>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

namespace stand {
namespace {

using namespace std;
using namespace std::chrono;

struct Row
{
    xmq::IntervalData data;
    double            brokerCpuPct {0};
    long              brokerRssMb {0};
};

using Sink = function<void(const string&, const LiveInterval&)>;
/// A scenario of the set is starting: the screen begins a table of its own here.
using ScenarioBegin = function<void(const string&, long durationSec)>;

/// The run writes into an explicit directory when one is given, then into the run file's `--out`
/// when it names one, and only otherwise gets a directory stamped when the run starts.
string runDirectory(const RunSpec& spec, const string& outOverride)
{
    if (!outOverride.empty())
    {
        return outOverride;
    }
    return spec.out.empty() ? runOutputDirectory(spec) : spec.out;
}

string shellQuote(const string& text)
{
    string quoted = "'";
    for (const char c: text)
    {
        quoted += c == '\'' ? "'\\''" : string(1, c);
    }
    return quoted + "'";
}

int call(const string& command, ostream& out, const string& logFile = {})
{
    out << "  " << command << endl;
    // A child inherits this process's stdout, which is the terminal the TUI is drawing on. When a
    // log file is given, send the child's output there too - printing the command to `out` is not
    // enough to keep Python's preflight and IP setup off the screen.
    const auto redirected = logFile.empty() ? command : command + " >> " + shellQuote(logFile) + " 2>&1";
    return system(redirected.c_str());
}

vector<string> scenarioNames(const filesystem::path& setFile)
{
    vector<string> names;
    ifstream input(setFile);
    string line;
    while (getline(input, line))
    {
        const auto first = line.find_first_not_of(" \t\r\n");
        if (first == string::npos || line[first] == '#')
        {
            continue;
        }
        const auto last = line.find_last_not_of(" \t\r\n");
        names.push_back(line.substr(first, last - first + 1));
    }
    return names;
}

string timeText(long seconds)
{
    ostringstream out;
    out << (seconds / 60) << ':' << setw(2) << setfill('0') << (seconds % 60);
    return out.str();
}

string us(double value)
{
    ostringstream out;
    out << static_cast<long>(value) << "us";
    return out.str();
}

/// A scenario's part of the record: its table, and the run's own figures once it has closed.
struct ScenarioResult
{
    string                             name;
    vector<Row>                        rows;
    optional<xmq::RoundTripLatency::Totals> totals;
};

string timeStamp(const chrono::system_clock::time_point& at, const char* format)
{
    const auto time = chrono::system_clock::to_time_t(at);
    tm         parts {};
    localtime_r(&time, &parts);
    char buffer[64] {};
    strftime(buffer, sizeof(buffer), format, &parts);
    return buffer;
}

void writeRecord(const filesystem::path& path, const RunSpec& spec,
                 const vector<ScenarioResult>& results, long elapsedSec,
                 const chrono::system_clock::time_point& startedAt, const bool sshToBroker)
{
    ofstream out(path, ios::trunc);
    out << "Server:   " << spec.broker << '\n'
        << "Version:  " << spec.version << '\n'
        << "Host:     " << spec.server << '\n'
        << "Client:   xmq_runner, shared xmq_scn_worker, typed interval callback\n"
        << "Date:     " << timeStamp(startedAt, "%Y-%m-%d") << '\n'
        << "Started:  " << timeStamp(startedAt, "%Y-%m-%d %H:%M:%S %Z") << '\n'
        << "Total execution time: " << timeText(elapsedSec) << '\n'
        << "Campaign status: passed\n\n";
    if (spec.restartBroker && sshToBroker)
    {
        out << "Broker restarted before each scenario.\n\n";
    }
    else if (spec.restartBroker)
    {
        out << "Broker not restarted: no passwordless ssh to " << spec.server << ".\n\n";
    }
    if (!sshToBroker)
    {
        out << "No passwordless ssh to " << spec.server
            << ": broker persistence mode not switched and broker CPU/RSS not sampled (recorded as 0).\n\n";
    }
    for (const auto& result: results)
    {
        const auto& rows = result.rows;
        // The file name, not the path the set entry may have carried: a filed result and both
        // sides of a comparison are keyed by the test's name.
        const auto label = filesystem::path(result.name).filename().string();
        out << "Scenario: " << label << '\n'
            << "Interval        Count    Latency       Rate/s        p50        p90        p95        p99        RSS     CPU\n"
            << "────────────────────────────────────────────────────────────────────────────────────────────────────────────\n";
        for (const auto& row: rows)
        {
            const auto& d = row.data;
            // The columns of the table above, which are xmq_scn's own: the count ends at 21, the
            // average at 32, the rate at 45, p50..p99 at 56/67/78/89, "Mb" at 100 and the CPU at
            // 108. A row that does not line up with them is a table nobody can read.
            out << left << setw(10) << (to_string(duration_cast<milliseconds>(d.time_ms).count()) + "ms") << right
                << ' ' << setw(10) << d.count
                << ' ' << setw(10) << us(d.avg_us.count())
                << ' ' << setw(12) << d.rate
                << ' ' << setw(10) << us(d.p50_us.count())
                << ' ' << setw(10) << us(d.p90_us.count())
                << ' ' << setw(10) << us(d.p95_us.count())
                << ' ' << setw(10) << us(d.p99_us.count())
                << setw(8) << row.brokerRssMb << " Mb"
                << setw(8) << (to_string(static_cast<long>(row.brokerCpuPct + 0.5)) + "%") << '\n';
        }
        out << "────────────────────────────────────────────────────────────────────────────────────────────────────────────\n";

        if (result.totals && result.totals->count > 0 && !rows.empty())
        {
            const auto& totals = *result.totals;
            long       peakRss = 0;
            double     cpuSum = 0;
            double     cpuPeak = 0;
            long       minP50 = numeric_limits<long>::max();
            long       maxP50 = 0;
            for (const auto& row: rows)
            {
                peakRss = max(peakRss, row.brokerRssMb);
                cpuSum += row.brokerCpuPct;
                cpuPeak = max(cpuPeak, row.brokerCpuPct);
                const auto p50 = static_cast<long>(row.data.p50_us.count());
                minP50 = min(minP50, p50);
                maxP50 = max(maxP50, p50);
            }
            const auto windows = static_cast<long>(rows.size());
            const auto meanCpu = static_cast<long>(cpuSum / windows + 0.5);
            const auto peakCpu = static_cast<long>(cpuPeak + 0.5);

            // The shape every filed result and every comparison is read in: the count the run
            // delivered, the averages and percentiles of the deliveries themselves, then where
            // the run's own figures came from.
            // The two summary rows keep the columns of the table above them.
            const auto peakCpuText = to_string(peakCpu) + "%";
            out << left << setw(10) << "Total" << right
                << ' ' << setw(10) << totals.count
                << ' ' << setw(10) << "" << ' ' << setw(12) << ""
                << ' ' << setw(10) << "" << ' ' << setw(10) << "" << ' ' << setw(10) << "" << ' ' << setw(10) << ""
                << setw(8) << peakRss << " Mb" << setw(8) << peakCpuText << '\n'
                << left << setw(10) << "Average" << right
                << ' ' << setw(10) << ""
                << ' ' << setw(10) << us(totals.average.count())
                << ' ' << setw(12) << totals.rate
                << ' ' << setw(10) << us(totals.p50.count())
                << ' ' << setw(10) << us(totals.p90.count())
                << ' ' << setw(10) << us(totals.p95.count())
                << ' ' << setw(10) << us(totals.p99.count())
                << setw(8) << peakRss << " Mb" << setw(8) << peakCpuText << '\n' << '\n';

            out << "Percentiles\n"
                << left << setw(6) << "p50" << " " << totals.p50.count() << "us\n"
                << left << setw(6) << "p90" << " " << totals.p90.count() << "us\n"
                << left << setw(6) << "p95" << " " << totals.p95.count() << "us\n"
                << left << setw(6) << "p99" << " " << totals.p99.count() << "us\n";
            if (totals.count >= 1000)
            {
                out << left << setw(6) << "p99.9" << " " << totals.p99_9.count() << "us\n";
            }
            out << left << setw(6) << "max" << " " << totals.max.count() << "us\n" << right;

            out << "  interval p50 " << totals.p50.count() << "us over " << windows
                << " samples (as xmq_scn reports it), range " << minP50 << '-' << maxP50 << "us\n"
                << "  server CPU   mean " << meanCpu << "%, peak " << peakCpu << "%\n"
                << "  server RSS   " << peakRss << " Mb peak\n";
        }
        out << '\n';
    }
}

int executeRun(const RunSpec& spec, const string& outOverride, const string& logFile, const Sink& sink,
               const ScenarioBegin& beginScenario, const function<void(TestPhase)>& setTestPhase,
               const function<void(size_t)>& setAckLimit, const function<void(const string&)>& setWarning,
               const atomic<bool>& stop, mutex& stopMutex,
               function<void()>& stopRunner, ostream& out, string& failureOut)
{
    // When the campaign started, for the record's Date and Started lines.
    const auto startedAt = chrono::system_clock::now();
    // The engine's progress lines go to the same log as this driver's messages. A managed run
    // must never write over the terminal screen that is drawing the same intervals from callbacks.
    struct OutputGuard
    {
        reference_wrapper<ostream> previous;
        explicit OutputGuard(ostream& target) : previous(xmq::scn::scenarioOutput) { xmq::scn::scenarioOutput = target; }
        ~OutputGuard() { xmq::scn::scenarioOutput = previous; }
    } outputGuard(out);

    const auto loadTest = loadTestDirectory();
    // The run's scenarios: the array the run file carries, or the names of a Scenario-Set-*.txt
    // file for a run file written before scenarios were an array.
    vector<string> names = spec.scenarios;
    if (names.empty() && !spec.setFile.empty())
    {
        const auto setFile = filesystem::path(spec.setFile).is_absolute() ? filesystem::path(spec.setFile)
                                                                          : loadTest / spec.setFile;
        if (!filesystem::exists(setFile))
        {
            out << "xmq_runner: no scenario set at " << setFile << endl;
            return 2;
        }
        names = scenarioNames(setFile);
    }
    if (names.empty())
    {
        out << "xmq_runner: no scenarios to run" << endl;
        return 2;
    }
    const auto outDir = filesystem::path(runDirectory(spec, outOverride));
    filesystem::create_directories(outDir);
    const auto record = outDir / "record.txt";
    out << "xmq_runner: " << names.size() << " scenario(s), output " << outDir << endl;

    if (!spec.skipPreflight)
    {
        if (call("python3 " + shellQuote((loadTest / "preflight.py").string()), out, logFile) != 0)
        {
            out << "xmq_runner: preflight reported a problem" << endl;
        }
        if (spec.restartBroker && !spec.server.empty())
        {
            const auto serverPreflight = "python3 " + shellQuote((loadTest / "preflight.py").string()) +
                                         " -H " + shellQuote(spec.server) + " -r server";
            if (call(serverPreflight, out, logFile) != 0)
            {
                out << "xmq_runner: server preflight reported a problem" << endl;
            }
        }
    }
    const auto ipCommand = "python3 " + shellQuote((loadTest / "make_ip_addresses.py").string()) +
                           " --iface " + shellQuote(spec.nic) + " --subnet " + shellQuote(spec.subnet) +
                           " --prefix-len 24 --first " + shellQuote(spec.firstOctet) +
                           " --count " + shellQuote(spec.count);
    if (call(ipCommand, out, logFile) != 0)
    {
        out << "xmq_runner: source address setup failed" << endl;
        return 1;
    }

    // The record still carries the broker's CPU and RSS. A small sampler updates the figures
    // outside the engine thread; the interval callback takes the mean of the samples since the
    // previous interval and starts the next one from zero.
    //
    // CPU is differenced from /proc/<pid>/stat between samples, not asked of ps. ps reports an
    // average over the whole life of the process: a broker that ran the previous scenario drags
    // its history into this one's table, and one started for this run climbs from zero through the
    // whole run - the 1.2.3 set carried exactly that, 54% in the first interval rising to 182% in
    // the last while the broker was burning 437%. The two readings are not the same quantity, and
    // a series recorded with either cannot be compared with one recorded with the other.
    struct BrokerStats { double cpu {0}; long rss {0}; };
    struct Sample { int pid {0}; long long ticks {0}; steady_clock::time_point at {}; };
    mutex             statsMutex;
    BrokerStats       stats;
    Sample            previous;
    double            cpuSum = 0;
    long              cpuSamples = 0;
    long              rssPeak = 0;
    atomic<bool>      sampling {true};
    // The sampler needs the broker's process, which is not one name for every broker: EMQX is
    // beam.smp, Mosquitto is mosquitto, FlashMQ is flashmq, and HiveMQ runs as a JVM whose
    // process is java. pgrep -x xmq_server finds nothing on any of them, and the record then
    // carries zeros in its CPU and RSS columns. A machine may run more than one java process,
    // so the HiveMQ match is the command line rather than the name: one that starts with java
    // and carries the hivemq.jar it was given. The ^java anchor keeps the pattern off every
    // other process, the shell carrying the pattern included. The broker name is matched without
    // regard to case: a run whose broker was typed "FLashMQ" still selects flashmq, not xmq_server,
    // so one mistyped capital does not silently zero the CPU and RSS columns. A broker not known
    // here keeps the xmq_server default.
    string brokerLower = spec.broker;
    transform(brokerLower.begin(), brokerLower.end(), brokerLower.begin(),
              [](unsigned char c) { return static_cast<char>(tolower(c)); });
    const auto pgrep = brokerLower == "flashmq"              ? string("pgrep -x flashmq")
                       : brokerLower == "mosquitto"         ? string("pgrep -x mosquitto")
                       : brokerLower.starts_with("emqx")    ? string("pgrep -x beam.smp")
                       : brokerLower.starts_with("hivemq")  ? string("pgrep -f \"^java .*hivemq.jar\"")
                                                            : string("pgrep -x xmq_server");
    // hz from the broker's own clock ticks, since the ticks in /proc/pid/stat are in those.
    const auto statsCommand = "ssh -o BatchMode=yes " + shellQuote(spec.server) +
                              " 'pid=$(" + pgrep + " | head -1); [ -n \"$pid\" ] || exit 0;"
                              " echo $pid;"
                              " awk \"{print \\$14 + \\$15}\" /proc/$pid/stat;"
                              " awk \"/VmRSS/{print \\$2}\" /proc/$pid/status;"
                              " getconf CLK_TCK'";
    thread sampler([&]
    {
        while (sampling)
        {
            // stderr is the terminal the TUI draws on: when the broker is between its stop and its
            // start, awk's "cannot open /proc/<pid>/status" lands in the middle of the frame. Only
            // stdout is the sample.
            if (FILE* pipe = popen((statsCommand + " 2>/dev/null").c_str(), "r"); pipe != nullptr)
            {
                int       pid = 0;
                int       hz = 0;
                long long ticks = 0;
                long      rssKb = 0;
                if (fscanf(pipe, "%d %lld %ld %d", &pid, &ticks, &rssKb, &hz) == 4 && hz > 0)
                {
                    const auto now = steady_clock::now();
                    lock_guard<mutex> lock(statsMutex);
                    if (previous.pid != pid)
                    {
                        // A restarted broker has its own history; this interval starts from here.
                        cpuSum = 0;
                        cpuSamples = 0;
                        rssPeak = 0;
                    }
                    else if (now > previous.at)
                    {
                        const auto elapsedMs = duration_cast<milliseconds>(now - previous.at).count();
                        if (elapsedMs >= 500)
                        {
                            const auto rate = static_cast<double>(ticks - previous.ticks) * 100.0 /
                                              (static_cast<double>(hz) * static_cast<double>(elapsedMs) / 1000.0);
                            cpuSum += rate;
                            ++cpuSamples;
                        }
                    }
                    previous = {pid, ticks, now};
                    rssPeak = max(rssPeak, rssKb / 1024);
                    stats = {cpuSamples > 0 ? cpuSum / static_cast<double>(cpuSamples) : stats.cpu, rssPeak};
                }
                pclose(pipe);
            }
            this_thread::sleep_for(seconds(2));
        }
    });
    struct SamplerGuard
    {
        atomic<bool>& flag;
        thread&       worker;
        ~SamplerGuard() { flag = false; if (worker.joinable()) { worker.join(); } }
    } samplerGuard {sampling, sampler};

    // One ssh round to the broker host, done once before the first scenario instead of once per
    // scenario. BatchMode is the difference between "ssh refused, the host is unreachable" and
    // "ssh is waiting for a password": in the second case the command never runs, and the exit
    // status says nothing about the broker. With no ssh the run still measures everything it can -
    // scenarios, record, filing - and the broker's CPU and RSS stay at 0, the same way the sampler
    // above reports them when it gets nothing back.
    bool sshToBroker = true;
    {
        const auto probeCommand = "ssh -o BatchMode=yes -o ConnectTimeout=5 " + shellQuote(spec.server) +
                                  " true </dev/null";
        if (call(probeCommand, out, logFile) != 0)
        {
            sshToBroker = false;
            const auto warning = "no passwordless ssh to " + spec.server +
                                 "; continuing without broker restart before tests, persistence mode switch, "
                                 "or broker CPU/RSS (recorded as 0)";
            out << "xmq_runner: WARNING: " << warning << endl;
            setWarning(warning);
        }
    }

    sptk::Strings addresses;
    const auto first = stoi(spec.firstOctet);
    for (int index = 0; index < stoi(spec.count); ++index)
    {
        addresses.emplace_back(spec.subnet + "." + to_string(first + index));
    }

    const auto started = steady_clock::now();
    vector<ScenarioResult> results;
    for (const auto& name: names)
    {
        if (stop)
        {
            break;
        }
        // A set entry is normally a bare file name. Only an absolute path is complete; treating
        // any *.scn name as absolute would look for it in the TUI's working directory.
        auto         scenarioFile = filesystem::path(name);
        if (!scenarioFile.is_absolute())
        {
            scenarioFile = loadTest / scenarioFile;
        }
        if (scenarioFile.extension() != ".scn")
        {
            scenarioFile += ".scn";
        }
        if (!filesystem::exists(scenarioFile))
        {
            failureOut = "no scenario file " + scenarioFile.string();
            out << "xmq_runner: " << failureOut << endl;
            return 1;
        }
        xmq::scn::ScenarioRunner runner(scenarioFile.string());
        auto persistenceMode = string {"off"};
        bool persistenceModeGiven = false;
        const auto& configuredPersistence = runner.scenario().m_parameters.m_persistence;
        if (!configuredPersistence.isNull())
        {
            const auto configured = string {configuredPersistence.asString().c_str()};
            if (!configured.empty())
            {
                if (configured != "off" && configured != "on" && configured != "durable")
                {
                    failureOut = "scenario " + scenarioFile.filename().string() +
                                 ": parameters.persistence is '" + configured +
                                 "'; expected off, on or durable";
                    out << "xmq_runner: " << failureOut << endl;
                    return 1;
                }
                persistenceMode = configured;
                persistenceModeGiven = true;
            }
        }
        string persistenceDatabaseUri;
        const auto& configuredPersistenceDatabaseUri =
            runner.scenario().m_parameters.m_persistence_database_uri;
        if (!configuredPersistenceDatabaseUri.isNull())
        {
            persistenceDatabaseUri = string {configuredPersistenceDatabaseUri.asString().c_str()};
            const auto first = persistenceDatabaseUri.find_first_not_of(" \t\r\n");
            const auto last = persistenceDatabaseUri.find_last_not_of(" \t\r\n");
            persistenceDatabaseUri = first == string::npos ? string {} :
                                     persistenceDatabaseUri.substr(first, last - first + 1);
        }
        if (!persistenceDatabaseUri.empty())
        {
            auto lower = persistenceDatabaseUri;
            transform(lower.begin(), lower.end(), lower.begin(),
                      [](const unsigned char c) { return static_cast<char>(tolower(c)); });
            const bool disable = lower == "none" || lower == "off";
            if (!persistenceModeGiven && !disable)
            {
                persistenceMode = "on";
            }
            if (persistenceMode == "off" && !disable)
            {
                failureOut = "scenario " + scenarioFile.filename().string() +
                             ": parameters.persistence_database_uri requires parameters.persistence "
                             "on or durable; off does not select a storage backend";
                out << "xmq_runner: " << failureOut << endl;
                return 1;
            }
            if (persistenceMode == "durable")
            {
                const auto separator = lower.find("://");
                const auto scheme = separator == string::npos ? lower : lower.substr(0, separator);
                if (scheme != "redis" && scheme != "rediss")
                {
                    failureOut = "scenario " + scenarioFile.filename().string() +
                                 ": parameters.persistence_database_uri scheme '" + scheme +
                                 "' cannot be used with parameters.persistence durable; durable mode "
                                 "requires Redis (redis:// or rediss://)";
                    out << "xmq_runner: " << failureOut << endl;
                    return 1;
                }
            }
        }
        // Switch persistence for every scenario to the mode its parameters name. The helper
        // restarts the broker when the mode changes, and with --force-restart also when the run
        // asks for a restart before every scenario. A failed switch aborts the scenario. Without
        // passwordless ssh there is nothing to switch: the run measures the broker as it is
        // configured, and its CPU and RSS stay at 0 (see the probe above).
        auto persistenceCommand = "python3 /usr/local/share/xmq/broker_persistent_mode.py " +
                                  shellQuote(spec.broker) + " " + persistenceMode;
        if (!persistenceDatabaseUri.empty())
        {
            persistenceCommand += " --backend-uri " + shellQuote(persistenceDatabaseUri);
        }
        if (spec.restartBroker)
        {
            persistenceCommand += " --force-restart";
        }
        // Login shell so ~/.profile exports XMQ_ADMIN_PASSWORD on a database-backed XMQ node.
        const auto persistenceRemote = "bash -lc " + shellQuote(persistenceCommand);
        const auto persistence = "ssh -o BatchMode=yes " + shellQuote(spec.server) + " " + shellQuote(persistenceRemote);
        const auto persistenceRc = sshToBroker ? call(persistence, out, logFile) : 0;
        if (persistenceRc != 0)
        {
            // The helper writes the specific refusal (for example an unsupported broker name) to
            // the run log, while the screen only shows failureOut. Carry the last non-empty line
            // into failureOut so the screen says what failed instead of only which host. Only the
            // command's own output is read, not the echoed ssh line: with `ssh host 'cmd'` both go
            // to the log, and a detail taken from the echo would name the command as the refusal.
            string detail;
            if (!logFile.empty())
            {
                ifstream logInput(logFile);
                for (string line; getline(logInput, line);)
                {
                    const auto first = line.find_first_not_of(" \t\r");
                    if (first == string::npos)
                    {
                        continue;
                    }
                    const auto trimmed = line.substr(first);
                    // The echoed command is not the helper's output: "ssh -o ..." or "bash -lc ..."
                    // is the call() log line, and taking it as the refusal would print the whole
                    // command line as the diagnostic.
                    if (trimmed.starts_with("ssh ") || trimmed.starts_with("bash -lc "))
                    {
                        continue;
                    }
                    detail = trimmed;
                }
            }
            failureOut = "broker persistence switch failed on " + spec.server;
            if (!detail.empty())
            {
                failureOut += ": " + detail;
            }
            int exitStatus = 0;
            bool  exited = false;
#ifdef WIFEXITED
            exited = WIFEXITED(persistenceRc) && (exitStatus = WEXITSTATUS(persistenceRc), true);
#endif
            if (exited && exitStatus == 2)
            {
                // A broker outside the five with automatic persistence/restart control is not a
                // reason to refuse the run: skip the switch and let the scenario measure the
                // broker as it is configured. The user gets the concrete warning in run.log
                // instead of an opaque failed campaign.
                out << "xmq_runner: WARNING: " << detail
                    << "; continuing without persistence switch" << (spec.restartBroker ? " or broker restart" : "")
                    << endl;
                failureOut.clear();
            }
            else if (exited && exitStatus == 255)
            {
                // The probe said the host answers ssh; it stopped answering between the probe and
                // this scenario (OpenSSH exits 255 on its own connection failures). The run keeps
                // going: the persistence switch is a convenience, and the record's CPU and RSS
                // columns carry 0 for the scenario without it.
                sshToBroker = false;
                const auto warning = "ssh to " + spec.server +
                                     " stopped answering; continuing without broker restart before tests, "
                                     "persistence mode switch, or broker CPU/RSS (recorded as 0)";
                out << "xmq_runner: WARNING: " << warning << endl;
                setWarning(warning);
                failureOut.clear();
            }
            else
            {
                out << "xmq_runner: " << failureOut << endl;
                return 1;
            }
        }
        out << "xmq_runner: " << name << " running" << endl;
        results.push_back(ScenarioResult {name, {}, {}});

        auto& scenario = runner.scenario();
        scenario.m_server.m_hostname = sptk::String(spec.server);
        // Keep the scenario's own port: a plain scenario names 1883, while an encrypted scenario
        // names its TLS listener (8883 for the bench set) and the engine selects TLS from the
        // scenario's "encrypted" flag. Default only when the file leaves the port out.
        if (scenario.m_server.m_port.isNull() || scenario.m_server.m_port.asInteger() == 0)
        {
            scenario.m_server.m_port = 1883;
        }
        scenario.m_server.m_username = sptk::String(spec.brokerUser);
        scenario.m_server.m_password = sptk::String(spec.brokerPassword);
        const auto durationSec = scenario.m_parameters.m_duration_sec.asInteger();
        beginScenario(name, durationSec);
        // The CLI path sets these in Scenario::executeScenario(); without them the engine runs
        // with an empty topic namespace and no client-side logger, which changes reconnect and
        // delivery behaviour on a 100k-session P2P run.
        runner.enableTopicNamespace();
        auto clientLog = make_shared<sptk::StreamLogEngine>(out);
        clientLog->minPriority(sptk::LogPriority::Info);
        runner.logEngine(clientLog);
        runner.bindAddresses(addresses);
        // Only scenarios with a publish loop have an ACK window; Connections and Subscriptions
        // have none, so their property stays 0 and the screen shows ACK limit: off.
        if (runner.type() != "Connections" && runner.type() != "Subscriptions")
        {
            runner.autoAckWindow();
        }
        runner.warmup(seconds(30));
        runner.runOutput(true);
        runner.resultInterval(milliseconds(max<int64_t>(1000, durationSec * 100)));

        {
            lock_guard<mutex> lock(stopMutex);
            stopRunner = [&runner] { runner.requestStop(); };
        }
        mutex queueMutex;
        queue<Row> rows;
        runner.intervalCallback([&](const xmq::IntervalData& data)
        {
            // Connect-phase windows are setup, not a result; only publish-phase intervals belong
            // in the table and in the record (Connections scenarios mark their connect windows).
            if (!data.measured)
            {
                return;
            }
            double cpu = 0; long rss = 0;
            {
                lock_guard<mutex> lock(statsMutex);
                cpu = stats.cpu;
                rss = stats.rss;
                // The next interval measures itself, not this interval's samples carried into it.
                cpuSum = 0;
                cpuSamples = 0;
                rssPeak = 0;
            }
            lock_guard<mutex> lock(queueMutex);
            rows.push(Row {data, cpu, rss});
            sink(name, LiveInterval {data, cpu, rss});
        });

        atomic<bool> done {false};
        atomic<bool> failed {false};
        string       failure;
        thread worker([&]
        {
            try
            {
                runner.run();
            }
            catch (const exception& e)
            {
                if (const auto* xmqError = dynamic_cast<const sptk::Exception*>(&e))
                {
                    failure = string(xmqError->message());
                }
                else
                {
                    failure = e.what();
                }
                failed = true;
                failureOut = failure;
                out << "xmq_runner: scenario failed: " << failure << endl;
            }
            done = true;
        });
        while (!done && !stop)
        {
            if (runner.measuring())
            {
                setTestPhase(TestPhase::Measuring);
            }
            else if (runner.warmingUp())
            {
                setTestPhase(TestPhase::WarmingUp);
            }
            setAckLimit(runner.ackWindowLimit());
            {
                lock_guard<mutex> lock(queueMutex);
                while (!rows.empty())
                {
                    results.back().rows.push_back(rows.front());
                    rows.pop();
                }
            }
            this_thread::sleep_for(milliseconds(200));
        }
        setAckLimit(runner.ackWindowLimit());
        if (stop)
        {
            runner.requestStop();
        }
        worker.join();
        // The engine's clients are disconnected here, on the thread that owns the run, once its
        // loop has returned. A stopped or failed run must not leave sessions on the broker: the
        // next scenario reuses the process-wide topic namespace and client ids, so a leftover
        // session is a session takeover, and the run that follows loses its clients to it.
        setTestPhase(TestPhase::DisconnectingClients);
        runner.disconnectClients();
        setTestPhase(TestPhase::Finished);
        // The run's own figures, taken before the engine goes out of scope with the scenario.
        results.back().totals = runner.summary();
        lock_guard<mutex> lock(stopMutex);
        stopRunner = {};
        if (stop)
        {
            return 0;
        }
        if (failed)
        {
            // The exception is the failure. Do not write a passing record over a partial run: the
            // diagnostic is in run.log and file_results.py would refuse a failed XMQ record anyway.
            return 1;
        }
    }

    const auto elapsed = duration_cast<seconds>(steady_clock::now() - started).count();
    writeRecord(record, spec, results, static_cast<long>(elapsed), startedAt, sshToBroker);
    out << "xmq_runner: record " << record << endl;
    if (spec.fileResults)
    {
        const auto resultsDir = filesystem::path(loadTest) / "results";
        const auto command = "python3 " + shellQuote((loadTest / "file_results.py").string()) +
                             " --env " + shellQuote(spec.env) + " --results-dir " + shellQuote(resultsDir.string()) +
                             " " + shellQuote(record.string());
        if (call(command, out, logFile) != 0)
        {
            out << "xmq_runner: filing the record failed" << endl;
            return 1;
        }
    }
    return 0;
}

} // namespace

ManagedRun::~ManagedRun()
{
    stop();
    if (m_thread.joinable())
    {
        m_thread.join();
    }
}

void ManagedRun::start(const RunSpec& spec, const std::string& outDir, const std::string& logFile)
{
    lock_guard<mutex> lock(m_mutex);
    if (m_running)
    {
        return;
    }
    m_stop = false;
    m_finished = false;
    m_exitCode = 0;
    m_error.clear();
    m_warning.clear();
    m_scenarios.clear();
    m_scenario.clear();
    m_testPhase = TestPhase::ConnectingClients;
    m_record = (filesystem::path(runDirectory(spec, outDir)) / "record.txt").string();
    m_startedAt = steady_clock::now();
    m_running = true;
    m_thread = thread([this, spec, outDir, logFile]
    {
        const auto sink = [this](const string& name, const LiveInterval& interval)
        {
            lock_guard<mutex> lock(m_mutex);
            // Normally beginScenario() opened the table; this guards a caller that only ever
            // reports intervals.
            if (m_scenarios.empty() || m_scenarios.back().name != name)
            {
                m_scenarios.push_back(LiveScenario {name});
            }
            m_scenarios.back().intervals.push_back(interval);
        };
        const auto begin = [this](const string& name, long durationSec)
        {
            lock_guard<mutex> lock(m_mutex);
            // One table per test: the scenario before this one is complete, and its intervals stay
            // with it, so the screen's arrows can still reach them.
            if (!m_scenarios.empty())
            {
                m_scenarios.back().finished = true;
            }
            m_scenarios.push_back(LiveScenario {name, durationSec});
            m_scenario = name;
            m_testPhase = TestPhase::ConnectingClients;
        };
        ofstream log;
        string   failure;
        if (!logFile.empty())
        {
            log.open(logFile, ios::trunc);
        }
        const auto testPhase = [this](const TestPhase phase)
        {
            lock_guard<mutex> lock(m_mutex);
            m_testPhase = phase;
        };
        const auto ackLimit = [this](const size_t limit)
        {
            lock_guard<mutex> lock(m_mutex);
            if (!m_scenarios.empty())
            {
                m_scenarios.back().ackLimit = limit;
            }
        };
        const auto setWarning = [this](const string& warning)
        {
            lock_guard<mutex> lock(m_mutex);
            m_warning = warning;
        };
        ostream& out = log.is_open() ? static_cast<ostream&>(log) : cout;
        const auto code = executeRun(spec, outDir, logFile, sink, begin, testPhase, ackLimit, setWarning, m_stop, m_runnerMutex, m_stopRunner, out, failure);
        lock_guard<mutex> lock(m_mutex);
        if (!m_scenarios.empty())
        {
            m_scenarios.back().finished = true;
        }
        m_testPhase = TestPhase::Finished;
        m_exitCode = code;
        m_error = failure;
        m_finished = true;
        m_running = false;
    });
}

void ManagedRun::stop()
{
    // Only signal. Calling into the engine from the UI thread races with the worker thread's own
    // stop()/disconnectClients(): two clears of the client vector give a double free. The worker
    // sees this flag at its next tick and stops the scenario itself.
    m_stop = true;
}

size_t ManagedRun::intervalCount() const
{
    lock_guard<mutex> lock(m_mutex);
    size_t count = 0;
    for (const auto& scenario: m_scenarios)
    {
        count += scenario.intervals.size();
    }
    return count;
}

ManagedRun::Snapshot ManagedRun::snapshot() const
{
    lock_guard<mutex> lock(m_mutex);
    Snapshot result;
    result.running = m_running;
    result.finished = m_finished;
    result.testPhase = m_testPhase;
    result.exitCode = m_exitCode;
    result.elapsedSec = static_cast<long>(duration_cast<seconds>(steady_clock::now() - m_startedAt).count());
    result.scenario = m_scenario;
    result.scenarios = m_scenarios;
    result.record = m_record;
    result.error = m_error;
    result.warning = m_warning;
    return result;
}

int runHeadless(const RunSpec& spec)
{
    atomic<bool> stop {false};
    mutex stopMutex;
    function<void()> stopRunner;
    string failure;
    return executeRun(spec, {}, {}, [](const string&, const LiveInterval&) {}, [](const string&, long) {},
                      [](TestPhase) {}, [](size_t) {}, [](const string&) {}, stop, stopMutex, stopRunner, cout, failure);
}

} // namespace stand
