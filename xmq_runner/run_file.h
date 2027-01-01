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
    std::string env;                  ///< From XMQ_ENV at load/start time (Bench when unset).
    /// Scenarios to run, without extensions, in run order: the run file's own Python array and
    /// the --scenario list stand_run.py passes to run_scenario_set.py.
    std::vector<std::string> scenarios;
    std::string server;               ///< Filled from the server settings file at run time.
    std::string sshUser;              ///< PRIMARY_SSH_USER, empty when unset (ssh as the current user).
    std::string brokerUser;           ///< Filled from the server settings file at run time.
    std::string brokerPassword;       ///< Filled from the server settings file at run time.
    int         brokerPort {0};       ///< PRIMARY_BROKER's port.
    int         brokerTlsPort {0};    ///< PRIMARY_BROKER_TLS's port.
    std::string nic;                  ///< CLIENT_NIC from the server settings file.
    std::string subnet;               ///< CLIENT_SUBNET from the server settings file.
    std::string firstOctet;           ///< CLIENT_FIRST from the server settings file.
    std::string count;                ///< CLIENT_COUNT from the server settings file.
    std::string profile;              ///< Settings profile name; empty uses XMQ_SCN_PROFILE or current_profile.
    std::string settle;               ///< --settle seconds, empty or "0" means no pause between scenarios.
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

/// The user's xmq_runner directory: ~/.config/xmq/xmq_runner, where the person keeps their own
/// scenarios, run files and xmq_scn.settings. Package files are never edited in place.
std::filesystem::path runDirectory();

/// The values the scripts and the runner take from xmq_scn.settings: server URI, client source
/// addresses and NIC. Throws sptk::Exception naming the file and the missing or malformed value.
struct RunTargetSettings
{
    std::string server;
    std::string sshUser;              ///< PRIMARY_SSH_USER; empty when unset.
    int         port {0};
    std::string brokerUser;
    std::string brokerPassword;
    int         tlsPort {0};
    std::string nic;
    std::string subnet;
    std::string firstOctet;
    std::string count;
};
[[nodiscard]] RunTargetSettings loadRunTargetSettings(const std::string& profile = {});
void applyRunTargetSettings(RunSpec& spec);

/// The ssh target for a run: "user@server" when PRIMARY_SSH_USER is set, the bare server when it
/// is not - the same account ssh would use today.
[[nodiscard]] std::string sshTarget(const std::string& server, const std::string& sshUser);

/// Environment name from XMQ_ENV, defaulting to Bench. Results live under
/// ~/xmq_runner/results/<env-name>; nothing else in the results path is configurable.
[[nodiscard]] std::string resultEnvironment();
[[nodiscard]] std::filesystem::path resultsBaseDirectory();
[[nodiscard]] std::filesystem::path resultsDirectoryForEnv(const std::string& environment);
[[nodiscard]] std::filesystem::path resultsDirectory();

/// The directory a start writes into: results/raw/<env>/<broker>/<version>/<run file>/<stamp>.
/// It carries the time of the start rather than the time the form was saved, so a run file reused
/// next week does not name last week's run.
std::string runOutputDirectory(const RunSpec& spec);

/// The most recent directory runOutputDirectory() produced for this run file, or empty when the
/// file has never been run. Used to watch a run file that names no --out of its own.
std::filesystem::path newestRunDirectory(const RunSpec& spec);

/// Scenario .scn files in the merged user and package view, without their extension, sorted and
/// deduplicated for the form's scenario checklist. A user file shadows a package file of the same
/// name.
std::vector<std::string> availableScenarios();

/// True when the scenario has a user copy in ~/.config/xmq/xmq_runner (which shadows the package
/// copy and is shown with a " (user)" suffix in the checklist).
[[nodiscard]] bool isUserScenario(const std::string& name);

/// Resolve a scenario name to its file: an absolute path as given, otherwise the user copy first
/// and the package copy second; the package path when neither exists.
[[nodiscard]] std::filesystem::path resolveScenarioPath(const std::string& name);

/// Run files from the merged user and package view, user copy winning a same-name package file.
std::vector<std::filesystem::path> availableRunFiles();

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

/// <stamp>.run.py under runDirectory().
std::filesystem::path defaultRunFile(const RunSpec& spec);

/// The whole script, ready to write and to run.
std::string toScript(const RunSpec& spec);

/// Reads a run file this program wrote, or one written by hand in the same shape. Unknown flags
/// are ignored; a missing flag keeps the default. Returns false if the file cannot be read.
bool fromScript(const std::filesystem::path& file, RunSpec& spec);

/// Why this cannot be run, in words meant for the person at the form. Empty when it can.
std::vector<std::string> validate(const RunSpec& spec);

} // namespace stand
