/**
 * Headless execution of a run file in the xmq_runner process.
 *
 * The scenario engine is the shared xmq_scn_worker library; intervals arrive through its typed
 * callback, not by reading INTERVAL lines back out of a file. Python helpers still prepare the
 * host and file the finished record; they are not a data channel.
 */
#pragma once

#include "run_file.h"

#include "IntervalData.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace stand {

/// What the current test is doing, as the run line on the screen reports it.
enum class TestPhase
{
    ConnectingClients,
    WarmingUp,
    Measuring,
    DisconnectingClients,
    Finished,
};

/// One measured interval, in the form the screen already draws.
struct LiveInterval
{
    xmq::IntervalData data;
    double            brokerCpuPct {0};
    long              brokerRssMb {0};
};

/// One scenario of the run as the screen sees it. Each keeps its own intervals: a set of four
/// tests is four tables, not one table that grows for forty minutes and loses the name of the
/// test whose numbers are on screen.
struct LiveScenario
{
    std::string               name;
    long                      durationSec {0};
    std::vector<LiveInterval> intervals;
    bool                      finished {false};
    size_t                    ackLimit {0}; ///< Final/current ACK window of this scenario.
};

/// A run driven by this process, with intervals delivered as they close.
class ManagedRun final
{
public:
    ~ManagedRun();

    void start(const RunSpec& spec, const std::string& outDir = {}, const std::string& logFile = {});
    void stop();

    /// Copy the current state out under the lock, for the screen's tick.
    struct Snapshot
    {
        bool                    running {false};
        bool                    finished {false};
        TestPhase               testPhase {TestPhase::ConnectingClients};
        int                     exitCode {0};
        long                    elapsedSec {0};
        std::string             scenario;
        std::vector<LiveScenario> scenarios;
        std::string             record;
        std::string             error;
        std::string             warning;
    };
    Snapshot snapshot() const;

    /// Cheap count for the status line: copying every interval for each screen tick is wasteful.
    size_t intervalCount() const;

private:
    void execute(const RunSpec& spec, const std::string& outDir, const std::string& logFile);

    mutable std::mutex     m_mutex;
    std::thread            m_thread;
    std::atomic<bool>      m_stop {false};
    std::atomic<bool>      m_running {false};
    std::atomic<bool>      m_finished {false};
    int                    m_exitCode {0};
    std::chrono::steady_clock::time_point m_startedAt;
    std::string            m_scenario;
    TestPhase              m_testPhase {TestPhase::ConnectingClients};
    std::vector<LiveScenario> m_scenarios;
    std::string            m_record;
    std::string            m_error;
    std::string            m_warning;
    std::mutex             m_runnerMutex;
    std::function<void()>  m_stopRunner;
};

/// Execute one run file end to end and return its exit status (the CLI path).
int runHeadless(const RunSpec& spec);

} // namespace stand
