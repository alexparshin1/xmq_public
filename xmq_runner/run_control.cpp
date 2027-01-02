#include "run_control.h"

#include <sptk5/Exception.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <vector>

#ifndef _WIN32
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;
#endif

#include "platform.h"

using namespace std;
namespace fs = std::filesystem;

namespace stand {

namespace {

constexpr auto killAfter = chrono::seconds(5);

string failureDiagnostic(const string& path)
{
    ifstream input(path, ios::binary | ios::ate);
    const auto end = input.tellg();
    if (end <= 0)
    {
        return {};
    }
    constexpr streamoff limit = 16 * 1024;
    const bool truncated = end > limit;
    input.seekg(truncated ? end - limit : streampos(0));
    string line, last, diagnostic;
    if (truncated)
    {
        getline(input, line); // Skip a potentially partial line.
    }
    while (getline(input, line))
    {
        const auto first = line.find_first_not_of(" \t\r");
        if (first == string::npos)
        {
            continue;
        }
        line = line.substr(first, line.find_last_not_of(" \t\r") - first + 1);
        for (auto& ch: line)
        {
            if (static_cast<unsigned char>(ch) < 32 || ch == 127)
            {
                ch = ' ';
            }
        }
        if (line.starts_with("stand_run: ") && !line.starts_with("stand_run: WARNING:"))
        {
            diagnostic = line;
        }
        last = line;
    }
    return diagnostic.empty() ? last : diagnostic;
}

/// The run directory is created here rather than by stand_run.py so that the log and the pid file
/// have somewhere to live from the first moment: a start that fails immediately still says why.
bool ensureDirectory(const fs::path& directory, string& problem)
{
    error_code error;
    fs::create_directories(directory, error);
    if (error)
    {
        problem = "cannot create " + directory.string() + ": " + error.message();
        return false;
    }
    return true;
}

/// The pid file records the start time as well: a pid is enough to stop a process, but not enough
/// to say how long it has been running after the screen that started it is gone.
fs::path pidFile(const fs::path& out)
{
    return out / ".stand.pid";
}

// Field 22 of /proc/<pid>/stat is stable across exec, unlike cmdline. Skip comm
// as a unit: the parenthesized executable name may contain spaces and ')'.
string processStart(long pid)
{
#ifdef _WIN32
    (void)pid;
    return {};
#else
    ifstream stat("/proc/" + to_string(pid) + "/stat");
    string line;
    getline(stat, line);
    const auto end = line.rfind(')');
    if (end == string::npos)
    {
        return {};
    }
    istringstream fields(line.substr(end + 1));
    string value;
    if (!(fields >> value) || value == "Z" || value == "X")
    {
        return {};
    }
    for (int index = 4; index <= 22; ++index)
    {
        if (!(fields >> value))
        {
            return {};
        }
    }
    return value;
#endif
}

} // namespace

RunControl::RunControl(RunSpec spec)
    : m_spec(std::move(spec))
{
    if (!m_spec.out.empty())
    {
        m_state.record = (fs::path(m_spec.out) / "record.txt").string();
        m_state.log = (fs::path(m_spec.out) / "run.log").string();
    }

    if (m_spec.file.empty())
    {
        m_state.phase = RunPhase::NoRunFile;
        return;
    }
    m_state.phase = RunPhase::Idle;
    if (!m_spec.out.empty())
    {
        // A file with no --out is stamped when it starts, so there is nothing to attach to yet.
        attachToExisting();
    }
}

void RunControl::attachToExisting()
{
    readPidFile();
}

void RunControl::readPidFile()
{
    ifstream input(pidFile(m_spec.out));
    long     pid = 0;
    long     started = 0;
    if (!(input >> pid))
    {
        return;
    }
    input >> started;

    m_state.pid = pid;
    getline(input, m_state.monitorDir); // Consume the newline after the start time.
    getline(input, m_state.monitorDir);
    getline(input, m_processStart);
    if (!m_state.monitorDir.empty())
    {
        m_state.log = (fs::path(m_state.monitorDir) / "run.log").string();
        m_state.record = (fs::path(m_state.monitorDir) / "record.txt").string();
    }
    if (alive())
    {
        m_state.phase = RunPhase::Running;
        m_state.elapsedSec = max(0L, static_cast<long>(time(nullptr)) - started);
        m_startedAt = chrono::steady_clock::now() - chrono::seconds(m_state.elapsedSec);
        m_state.lastAction = "attached to the run already in progress";
    }
    else
    {
        m_state.phase = RunPhase::Idle;
        m_state.lastAction = "a previous run is no longer running";
    }
}

void RunControl::writePidFile() const
{
    ofstream output(pidFile(m_spec.out), ios::trunc);
    output << m_state.pid << '\n' << time(nullptr) << '\n' << m_state.monitorDir << '\n'
           << m_processStart << '\n';
}

bool RunControl::alive() const
{
#ifdef _WIN32
    // On Windows runs are owned in-process by ManagedRun; there is no /proc to attach to an
    // external shell run.
    (void)m_spec;
    return false;
#else
    if (m_state.pid <= 0)
    {
        return false;
    }
    if (kill(static_cast<pid_t>(m_state.pid), 0) != 0)
    {
        return false;
    }
    if (!m_processStart.empty())
    {
        return processStart(m_state.pid) == m_processStart;
    }
    // Compatibility for pid files written before the process start time was recorded.
    ifstream cmdline("/proc/" + to_string(m_state.pid) + "/cmdline", ios::binary);
    string   command((istreambuf_iterator<char>(cmdline)), istreambuf_iterator<char>());
    return command.find(m_spec.file.filename().string()) != string::npos;
#endif
}

bool RunControl::canStart() const
{
    return m_state.phase == RunPhase::Idle || m_state.phase == RunPhase::Exited;
}

bool RunControl::canStop() const
{
    return m_state.phase == RunPhase::Running;
}

bool RunControl::canFile() const
{
    if (m_state.phase == RunPhase::NoRunFile || m_state.phase == RunPhase::Running ||
        (m_state.phase == RunPhase::Exited && m_state.exitCode != 0 && m_ownedChild))
    {
        return false;
    }
    // This also works after reopening the screen, when waitpid cannot give us the old exit code.
    ifstream record(m_state.record);
    bool complete = false;
    for (string line; getline(record, line) && !line.starts_with("Summary -");)
    {
        if (line == "Campaign status: failed" || line.starts_with("Elapsed so far: "))
        {
            return false;
        }
        complete |= line.starts_with("Total execution time: ");
    }
    return complete;
}

void RunControl::setOverrides(const string& broker, const string& version)
{
    m_overrideBroker = broker;
    m_overrideVersion = version;
}

void RunControl::start()
{
    if (!canStart())
    {
        return;
    }

    m_state.failure.clear();
    m_state.warning.clear();
    try
    {
        applyRunTargetSettings(m_spec);
    }
    catch (const sptk::Exception& e)
    {
        m_state.lastAction = e.message();
        return;
    }
    // The directory names the run as it is started: results/raw/<broker>/<version>/<run file>/<time>.
    // A run file that names one keeps it; one that does not gets a directory of its own now.
    if (m_spec.out.empty())
    {
        m_spec.out = runOutputDirectory(m_spec);
    }
    m_state.record = (fs::path(m_spec.out) / "record.txt").string();
    m_state.log = (fs::path(m_spec.out) / "run.log").string();

    string problem;
    // Two starts in the same minute would share a directory and overwrite each other's record, so
    // the second one is told apart by a suffix rather than by a hidden subdirectory.
    error_code error;
    if (filesystem::exists(m_spec.out, error) && !filesystem::is_empty(m_spec.out, error))
    {
        const auto base = m_spec.out;
        for (int suffix = 2; suffix < 100; ++suffix)
        {
            const auto candidate = base + "-" + to_string(suffix);
            if (!filesystem::exists(candidate, error))
            {
                m_spec.out = candidate;
                break;
            }
        }
    }
    if (!ensureDirectory(m_spec.out, problem))
    {
        m_state.lastAction = problem;
        return;
    }

    // The run's own directory is the monitor directory: the path the screen shows is the path the
    // logs are in, with no temporary subdirectory between them.
    m_state.monitorDir = fs::absolute(m_spec.out).string();
    m_state.log = (fs::path(m_state.monitorDir) / "run.log").string();
    m_state.record = (fs::path(m_state.monitorDir) / "record.txt").string();

    // The run file's broker and version can be overridden for this one start, just as the old
    // trailing flags on stand_run.py were. The managed run then owns the scenario engine; this
    // screen is the only host process, so closing it ends the run.
    if (!m_overrideBroker.empty())
    {
        m_spec.broker = m_overrideBroker;
    }
    if (!m_overrideVersion.empty())
    {
        m_spec.version = m_overrideVersion;
    }
    m_managed = make_shared<ManagedRun>();
    m_managed->start(m_spec, m_state.monitorDir, m_state.log);

    m_state.exitCode = 0;
    m_state.pid = 0;
    m_ownedChild = false;
    m_state.testPhase = TestPhase::ConnectingClients;
    m_state.phase = RunPhase::Running;
    m_startedAt = chrono::steady_clock::now();
    m_stopping = false;
    m_state.lastAction.clear();
}

void RunControl::stop()
{
    if (!canStop())
    {
        return;
    }

    if (m_managed)
    {
        m_managed->stop();
        m_state.lastAction = "stopping the in-process run";
        return;
    }

#ifdef _WIN32
    m_state.lastAction = "stopping external runs is not supported on Windows";
#else
    // The process group, so the shell, the scripts and xmq_scn all get it; a broker restart is on
    // the far side of ssh and is left to fail its own way rather than half-done.
    if (kill(-static_cast<pid_t>(m_state.pid), SIGTERM) != 0 && kill(static_cast<pid_t>(m_state.pid), SIGTERM) != 0)
    {
        m_state.lastAction = string("cannot stop: ") + strerror(errno);
        return;
    }
    m_stopping = true;
    m_stopDeadline = chrono::steady_clock::now() + killAfter;
    m_state.lastAction = "stopping (SIGTERM)";
#endif
}

string RunControl::filingTarget() const
{
    // The record, not the run file, contains the broker and version used for this run.
    ifstream record(m_state.record);
    string line, broker, version;
    const auto value = [](const string& text)
    {
        const auto first = text.find_first_not_of(" \t\r");
        return first == string::npos ? string{} : text.substr(first, text.find_last_not_of(" \t\r") - first + 1);
    };
    while (getline(record, line) && !line.starts_with("Summary -"))
    {
        if (broker.empty() && line.starts_with("Server:"))
        {
            broker = value(line.substr(7));
        }
        if (version.empty() && line.starts_with("Version:"))
        {
            version = value(line.substr(8));
        }
        if (!broker.empty() && !version.empty())
        {
            break;
        }
    }
    // Match the directory naming in file_results.py.
    broker = value(broker.substr(0, broker.find('(')));
    for (auto& ch: broker)
    {
        if (ch == ' ') ch = '-';
    }
    return broker.empty() || version.empty() ? string{} : resultEnvironment() + "/" + broker + "/" + version;
}

void RunControl::file()
{
    if (!canFile())
    {
        return;
    }

    const auto script = loadTestDirectory() / "file_results.py";
    const auto result = platform::captureProcess({platform::pythonExecutable(), script.string(), m_state.record});

    vector<string> output;
    {
        istringstream lines(result.output);
        for (string line; getline(lines, line);)
        {
            while (!line.empty() && (line.back() == '\r'))
            {
                line.pop_back();
            }
            if (!line.empty())
            {
                output.push_back(line);
            }
        }
    }

    if (output.empty())
    {
        m_state.lastAction = "file_results.py printed nothing";
        return;
    }
    // The last line is what it concluded; anything before it is the detail of what was written.
    m_state.lastAction = output.back();
}

void RunControl::poll()
{
    if (m_managed)
    {
        if (m_state.phase != RunPhase::Running)
        {
            return;
        }
        const auto live = m_managed->snapshot();
        m_state.elapsedSec = live.elapsedSec;
        m_state.testPhase = live.testPhase;
        m_state.warning = live.warning;
        if (live.finished)
        {
            m_state.testPhase = TestPhase::Finished;
            m_state.phase = RunPhase::Exited;
            m_state.exitCode = live.exitCode;
            if (live.exitCode == 0)
            {
                m_state.lastAction = "run finished";
            }
            else
            {
                // The engine's own sentence, not just the status: "Not connected in MqttClient.cpp"
                // says what to look at, "run failed with status 1" does not.
                auto reason = live.error;
                if (const auto newline = reason.find('\n'); newline != string::npos)
                {
                    reason.erase(newline);
                }
                m_state.lastAction = reason.empty() ? "run failed with status " + to_string(live.exitCode)
                                                    : "run failed: " + reason;
            }
        }
        return;
    }

    if (m_state.phase != RunPhase::Running)
    {
        return;
    }

#ifdef _WIN32
    m_state.phase = RunPhase::Exited;
    m_state.exitCode = -1;
    m_state.lastAction = "external run control is not available on Windows";
    return;
#else
    int        status = 0;
    const auto result = waitpid(static_cast<pid_t>(m_state.pid), &status, WNOHANG);
    if (result == static_cast<pid_t>(m_state.pid))
    {
        m_state.phase = RunPhase::Exited;
        m_state.exitCode = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        if (m_state.exitCode == 0)
        {
            // A successful run reports nothing here; the line only explains a failure.
        }
        else if (m_stopping && WIFSIGNALED(status))
        {
            m_state.lastAction = "stopped";
        }
        else
        {
            m_state.lastAction = WIFSIGNALED(status) ? "run terminated by signal " + to_string(WTERMSIG(status))
                                                     : "run failed with status " + to_string(m_state.exitCode);
            m_state.failure = failureDiagnostic(m_state.log);
            if (m_state.failure.empty())
            {
                m_state.failure = "The run produced no readable diagnostic.";
            }
        }
        return;
    }

    if (m_stopping)
    {
        if (!alive())
        {
            m_state.phase = RunPhase::Exited;
            m_state.exitCode = -1;
            m_stopping = false;
            m_state.lastAction = "stopped";
            return;
        }
        if (chrono::steady_clock::now() > m_stopDeadline)
        {
            kill(-static_cast<pid_t>(m_state.pid), SIGKILL);
            m_state.lastAction = "stopping (SIGKILL)";
        }
        return;
    }

    m_state.elapsedSec = chrono::duration_cast<chrono::seconds>(chrono::steady_clock::now() - m_startedAt).count();

    // Not our child any more - the screen was restarted while the run went on - so the pid is all
    // there is to go by, and it says only whether the run is still there.
    if (result < 0 && !alive())
    {
        m_state.phase = RunPhase::Exited;
        m_state.exitCode = -1;
        m_state.lastAction = "run ended (exit status unknown: not started by this screen)";
    }
#endif
}

} // namespace stand
