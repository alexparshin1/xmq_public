/**
 * The settings of one bench run, and the file that carries them.
 *
 * A run file is a small Python script: it execs stand_run.py with one flag per line. That choice is
 * what makes the form worth having - the thing it writes is not a private format that only the
 * runner understands, it is the same invocation a person would type, so it can be read, edited,
 * diffed and run directly, and stand_run.py stays the only thing that decides what a run is.
 * Older run files are shell scripts that exec stand_run.sh; the loader accepts both.
 */
#pragma once

#include <cstddef>
#include <filesystem>
#include <string>
#include <vector>

namespace stand {

struct RunSpec
{
    std::string version;              ///< Broker version under test, e.g. 1.1.2.
    std::string broker {"XMQ"};       ///< Broker product name, e.g. FlashMQ.
    std::string env {"Bench"};        ///< Bench (home stand) or AWS: they are different instruments.
    /// Scenarios to run, without extensions, in run order: the run file's own Python array and
    /// the --scenario list stand_run.py passes to run_scenario_set.py. Empty means the run file
    /// names a set file in setFile, or that no scenario has been chosen yet.
    std::vector<std::string> scenarios;
    std::string setFile;              ///< A Scenario-Set-*.txt name, kept for run files written
                                      ///< before scenarios were an array; empty when scenarios is set.
    std::string server {"thinker11"};
    std::string brokerUser {"user"};
    std::string brokerPassword {"Secret#123"};
    std::string nic {"enp86s0"};
    std::string subnet {"10.1.1"};
    std::string firstOctet {"150"};
    std::string count {"29"};
    std::string benchDir;             ///< Optional; stand_run.py derives bench-<version> when empty.
    std::string out;                  ///< Where the run writes its per-scenario logs.
    std::string note;                 ///< Free-text line for the record.
    bool        restartBroker {false};  ///< Restart the broker before each scenario (--managed-profile).
    bool        fileResults {false};
    bool        keepOtherBrokers {false};
    bool        skipPreflight {false};

    /// Where this run file lives. Not part of the script's own content, only of its header.
    std::filesystem::path file;
};

/// The directory holding stand_run.py and the scenario sets: constructed once by the caller.
std::filesystem::path loadTestDirectory();

/// Shared run library, falling back to the checkout until the shared directory is provisioned.
std::filesystem::path runDirectory();
std::filesystem::path resultsDirectory();

/// The directory a start writes into: results/raw/<broker>/<version>/<run file>/<stamp>. It carries
/// the time of the start rather than the time the form was saved, so a run file reused next week
/// does not name last week's run.
std::string runOutputDirectory(const RunSpec& spec);

/// The most recent directory runOutputDirectory() produced for this run file, or empty when the
/// file has never been run. Used to watch a run file that names no --out of its own.
std::filesystem::path newestRunDirectory(const RunSpec& spec);

/// Scenario set files that exist next to stand_run.py, sorted, for the form's chooser.
std::vector<std::string> availableScenarioSets();

/// Scenario JSON files that exist next to stand_run.py, without their extension, sorted, for the
/// form's scenario checklist.
std::vector<std::string> availableScenarios();

/// The scenario names a set file lists, comments and blank lines dropped, exactly as
/// run_scenario_set.py reads them. Empty when the file cannot be read.
std::vector<std::string> scenariosOfSet(const std::string& setFile);

/// One filed result set: the directory file_results.py wrote for a broker and a version.
struct ResultInfo
{
    std::string broker;                       ///< Directory name under the environment, e.g. XMQ.
    std::string version;                      ///< Directory name under the broker, e.g. 1.2.1.
    std::string env;                          ///< Bench (home stand) or AWS.
    std::filesystem::path path;               ///< Directory holding the test tables.
    std::size_t tests {0};                    ///< How many test tables are filed there.
    std::filesystem::file_time_type modified; ///< Newest change among those files.

    std::string label() const;               ///< <broker>-<version>, as shown on the Results screen.
};

/// All filed result sets under results/{Bench,AWS}, one per <broker>-<version> per environment,
/// grouped by environment and sorted by broker and then newest version first.
std::vector<ResultInfo> availableResults();

/// Newest XMQ version that has published bench results, as the form's starting value.
std::string suggestedVersion();

/// results/raw/<stamp>-xmq<version>-bench, the same name stand_run.py would derive on its own.
std::string defaultOutDirectory(const RunSpec& spec);

/// A path as the screen should show it: relative to the LoadTest directory when it is under it,
/// because a run file's home is runs/ there and the full path is noise in a field this narrow.
std::string displayPath(const std::filesystem::path& path);

/// Resolves a path typed in the form: a relative one is taken as relative to the LoadTest
/// directory, which is where run files live, not to whatever directory the program was started in.
std::filesystem::path resolveRunPath(const std::filesystem::path& path);

/// <stamp>-xmq<version>.run.py under runDirectory().
std::filesystem::path defaultRunFile(const RunSpec& spec);

/// The whole script, ready to write and to run.
std::string toScript(const RunSpec& spec);

/// Reads a run file this program wrote, or one written by hand in the same shape. Unknown flags
/// are ignored; a missing flag keeps the default. Returns false if the file cannot be read.
bool fromScript(const std::filesystem::path& file, RunSpec& spec);

/// Why this cannot be run, in words meant for the person at the form. Empty when it can.
std::vector<std::string> validate(const RunSpec& spec);

} // namespace stand
