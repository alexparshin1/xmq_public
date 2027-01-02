#include "run_file.h"

#include "ServerSettings.h"
#include "platform.h"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <tuple>
#include <utility>

using namespace std;
namespace fs = std::filesystem;

namespace stand {

namespace {

/// Quoting for a Python string literal: the value is one list element, never shell text, so only
/// the characters that would end or escape the literal itself need handling.
string pyQuote(const string& value)
{
    string quoted {"\""};
    for (const auto character: value)
    {
        switch (character)
        {
        case '\\': quoted += "\\\\"; break;
        case '"':  quoted += "\\\""; break;
        case '\n': quoted += "\\n"; break;
        case '\t': quoted += "\\t"; break;
        case '\r': quoted += "\\r"; break;
        default:   quoted += character; break;
        }
    }
    quoted += '"';
    return quoted;
}

string unquote(const string& value)
{
    if (value.size() < 2)
    {
        return value;
    }
    if (value.front() == '\'' && value.back() == '\'')
    {
        return value.substr(1, value.size() - 2);
    }
    if (value.front() == '"' && value.back() == '"')
    {
        return value.substr(1, value.size() - 2);
    }
    return value;
}

string stamp()
{
    const auto now = chrono::system_clock::now();
    const auto time = chrono::system_clock::to_time_t(now);
    tm         parts {};
    platform::localTime(time, parts);
    char buffer[32] {};
    strftime(buffer, sizeof(buffer), "%Y-%m-%d-%H%M", &parts);
    return buffer;
}

/// Splits a shell line the way it would be read for these flags: whitespace between words, single
/// and double quotes grouping, backslash escaping the next character.
vector<string> splitWords(const string& line)
{
    vector<string> words;
    string         word;
    bool           inWord = false;
    char           quoteCharacter = 0;
    for (size_t at = 0; at < line.size(); ++at)
    {
        const auto character = line[at];
        if (quoteCharacter != 0)
        {
            if (character == quoteCharacter)
            {
                quoteCharacter = 0;
            }
            else if (character == '\\' && quoteCharacter == '"' && at + 1 < line.size())
            {
                word += line[++at];
            }
            else
            {
                word += character;
            }
            continue;
        }
        if (character == '\'' || character == '"')
        {
            quoteCharacter = character;
            inWord = true;
            continue;
        }
        if (character == '\\' && at + 1 < line.size())
        {
            word += line[++at];
            inWord = true;
            continue;
        }
        if (character == ' ' || character == '\t')
        {
            if (inWord)
            {
                words.push_back(word);
                word.clear();
                inWord = false;
            }
            continue;
        }
        word += character;
        inWord = true;
    }
    if (inWord)
    {
        words.push_back(word);
    }
    return words;
}

} // namespace

fs::path loadTestDirectory()
{
    // Resolve relative to the executable first: this supports both a checkout and an install
    // staged under a different prefix. System configuration can also be an absolute path.
    error_code error;
    const auto self = platform::executablePath();
    if (!self.empty())
    {
        const auto directory = self.parent_path();
        const auto installed = directory.parent_path() / XMQ_RUNNER_CONF_INSTALL_DESTINATION;
        if (fs::is_regular_file(installed / "stand_run.py", error) ||
            fs::is_regular_file(installed / "stand_run.sh", error))
        {
            return installed;
        }
        for (auto candidate = directory; !candidate.empty(); candidate = candidate.parent_path())
        {
            if (fs::is_regular_file(candidate / "LoadTest" / "stand_run.py", error) ||
                fs::is_regular_file(candidate / "LoadTest" / "stand_run.sh", error))
            {
                return candidate / "LoadTest";
            }
            if (candidate == candidate.parent_path())
            {
                break;
            }
        }
    }
    return XMQ_RUNNER_CONF_DIRECTORY;
}

vector<string> availableScenarios()
{
    set<string> names;
    error_code  error;
    const auto  collect = [&names](const fs::path& directory)
    {
        error_code scanError;
        if (!fs::is_directory(directory, scanError))
        {
            return;
        }
        for (const auto& entry: fs::directory_iterator(directory, scanError))
        {
            const auto name = entry.path().filename().string();
            if (!scanError && entry.is_regular_file(scanError) && name.ends_with(".scn"))
            {
                names.insert(name.substr(0, name.size() - 4));
            }
        }
    };
    collect(runDirectory());
    collect(loadTestDirectory());
    return {names.begin(), names.end()};
}

bool isUserScenario(const string& name)
{
    error_code error;
    return fs::is_regular_file(runDirectory() / (name + ".scn"), error);
}

fs::path resolveScenarioPath(const string& name)
{
    auto file = fs::path(name);
    if (file.is_absolute())
    {
        return file;
    }
    if (file.extension() != ".scn")
    {
        file += ".scn";
    }
    error_code error;
    const auto userPath = runDirectory() / file;
    if (fs::is_regular_file(userPath, error))
    {
        return userPath;
    }
    return loadTestDirectory() / file;
}

vector<fs::path> availableRunFiles()
{
    map<string, fs::path> byName;
    const auto collect = [&byName](const fs::path& directory)
    {
        error_code error;
        if (!fs::is_directory(directory, error))
        {
            return;
        }
        for (const auto& entry: fs::directory_iterator(directory, error))
        {
            const auto name = entry.path().filename().string();
            if (!error && entry.is_regular_file(error) &&
                (name.ends_with(".run.sh") || name.ends_with(".run.py")))
            {
                byName.insert_or_assign(name, entry.path());
            }
        }
    };
    // Package files first, user files second: a same-name user file shadows the package one.
    collect(loadTestDirectory());
    collect(runDirectory());
    vector<fs::path> paths;
    for (const auto& [name, path]: byName)
    {
        paths.push_back(path);
    }
    return paths;
}

namespace {

/// A result set is a directory of test tables at <env>/<broker>/<version>. The names come from the
/// directories, not from a Server: line that an old record can have left stale; a table's own
/// header is still the right source when a whole record is examined, but not for naming a folder.
optional<ResultInfo> readResultSet(const fs::path& directory, const string& env, const string& broker,
                                   const string& version)
{
    ResultInfo info;
    info.env = env;
    info.broker = broker;
    info.version = version;
    info.path = directory;
    info.modified = fs::file_time_type::min();
    error_code error;
    for (fs::directory_iterator it(directory, error), end; !error && it != end; it.increment(error))
    {
        const auto extension = it->path().extension();
        if (extension != ".txt" && extension != ".console")
        {
            continue;
        }
        error_code fileError;
        if (!it->is_regular_file(fileError))
        {
            continue;
        }
        // Only a .txt table is a test: comparison reads those and nothing else, so counting a
        // .console capture as one would promise a comparison the screen cannot make.
        if (extension == ".txt")
        {
            ++info.tests;
        }
        const auto modified = it->last_write_time(fileError);
        if (!fileError && modified > info.modified)
        {
            info.modified = modified;
        }
    }
    if (info.tests == 0)
    {
        return nullopt;
    }
    return info;
}

/// Version components for ordering. Any run of digits is a component and anything else separates
/// them, so "2.14.3-tcp" reads as 2.14.3 and "1.2.1-optimisation-1" as 1.2.1.1 — a digit that
/// follows a dash starts a new component instead of merging with the one before it. A component
/// too long for a long long (a date-shaped directory name, say) saturates instead of throwing:
/// this runs inside a sort comparator, where an exception would take the whole screen down.
vector<long long> versionParts(const string& version)
{
    vector<long long> parts;
    string            number;
    const auto        flush = [&parts, &number]
    {
        if (!number.empty())
        {
            parts.push_back(strtoll(number.c_str(), nullptr, 10));
            number.clear();
        }
    };
    for (const char character: version)
    {
        if (character >= '0' && character <= '9')
        {
            number += character;
        }
        else
        {
            flush();
        }
    }
    flush();
    return parts;
}

} // namespace

string ResultInfo::label() const
{
    // Same form as resultLabel(): broker and version, separated by a space, so a result is named
    // the same way on the Results screen and on the comparison headings.
    return broker + " " + version;
}

vector<ResultInfo> availableResults()
{
    vector<ResultInfo> found;
    error_code         baseError;
    const auto         base = resultsBaseDirectory();
    if (fs::is_directory(base, baseError))
    {
        for (const auto& envEntry: fs::directory_iterator(base, baseError))
        {
            error_code error;
            if (!envEntry.is_directory(error))
            {
                continue;
            }
            const auto envName = envEntry.path().filename().string();
            if (envName.empty() || envName == "." || envName == ".." || envName == "raw")
            {
                continue;
            }
            const auto root = envEntry.path();
            error_code scanError;
            for (fs::directory_iterator broker(root, scanError), end;
                 !scanError && broker != end; broker.increment(scanError))
            {
                error_code brokerError;
                if (!broker->is_directory(brokerError))
                {
                    continue;
                }
                const auto brokerName = broker->path().filename().string();
                // An archive directory kept under an environment is not a broker: a cluster series
                // is named after a version, and its subdirectories are named after scenarios.
                // A broker starts with a letter, a version with a digit.
                if (brokerName.empty() || !isalpha(static_cast<unsigned char>(brokerName.front())))
                {
                    continue;
                }
                for (fs::directory_iterator it(broker->path(), error), versionEnd;
                     !error && it != versionEnd; it.increment(error))
                {
                    error_code versionError;
                    if (!it->is_directory(versionError))
                    {
                        continue;
                    }
                    const auto version = it->path().filename().string();
                    if (version.empty() || !isdigit(static_cast<unsigned char>(version.front())))
                    {
                        continue;
                    }
                    if (auto result = readResultSet(it->path(), envName, brokerName, version))
                    {
                        found.push_back(*result);
                    }
                }
            }
        }
    }

    // One line per broker and version in an environment. A re-test replaces the directory, but if
    // two somehow remain, the newest set of tables is the one this screen shows.
    sort(found.begin(), found.end(), [](const ResultInfo& a, const ResultInfo& b)
    {
        return tie(a.env, a.broker, a.version) < tie(b.env, b.broker, b.version);
    });
    vector<ResultInfo> results;
    for (auto& entry: found)
    {
        if (!results.empty() && results.back().env == entry.env && results.back().broker == entry.broker &&
            results.back().version == entry.version)
        {
            if (entry.modified > results.back().modified ||
                (entry.modified == results.back().modified && entry.tests > results.back().tests))
            {
                results.back() = std::move(entry);
            }
            continue;
        }
        results.push_back(std::move(entry));
    }
    const auto envOrder = [](const string& env)
    {
        if (env == "Bench")
        {
            return 0;
        }
        if (env == "AWS")
        {
            return 1;
        }
        return 2;
    };
    sort(results.begin(), results.end(), [&](const ResultInfo& a, const ResultInfo& b)
    {
        if (a.env != b.env)
        {
            const auto orderA = envOrder(a.env);
            const auto orderB = envOrder(b.env);
            return orderA != orderB ? orderA < orderB : a.env < b.env;
        }
        if (a.broker != b.broker)
        {
            return a.broker < b.broker;
        }
        const auto parts = versionParts(a.version);
        const auto other = versionParts(b.version);
        if (parts != other)
        {
            return parts > other;
        }
        // "2.14.3-tcp" and "2.14.3-tls" read the same by number; the name breaks the tie, so the
        // order of the list does not change from run to run.
        return a.version > b.version;
    });
    return results;
}

string suggestedVersion()
{
    vector<string> versions;
    error_code     error;
    const auto     directory = resultsDirectoryForEnv("Bench") / "XMQ";
    for (const auto& entry: fs::directory_iterator(directory, error))
    {
        const auto name = entry.path().filename().string();
        // Published per-version directories are versions; a non-XMQ broker's directory carries its
        // own name and is not a version this form could run.
        if (entry.is_directory(error) && !name.empty() && name.find_first_not_of("0123456789.") == string::npos)
        {
            versions.push_back(name);
        }
    }
    if (versions.empty())
    {
        return {};
    }

    const auto parts = [](const string& version)
    {
        vector<int> numbers;
        string      number;
        for (const auto character: version + ".")
        {
            if (character == '.')
            {
                numbers.push_back(number.empty() ? 0 : stoi(number));
                number.clear();
            }
            else
            {
                number += character;
            }
        }
        return numbers;
    };
    return *max_element(versions.begin(), versions.end(), [&parts](const string& a, const string& b)
    {
        return parts(a) < parts(b);
    });
}

string defaultOutDirectory(const RunSpec& spec)
{
    return runOutputDirectory(spec);
}

string runOutputDirectory(const RunSpec& spec)
{
    const auto env = resultEnvironment();
    const auto broker = spec.broker.empty() ? string("XMQ") : spec.broker;
    const auto version = spec.version.empty() ? string("unknown") : spec.version;

    // The run file's own name is what a person recognises the set by, so it names the directory;
    // the invocation flags are what the file carries, not what identifies it.
    auto name = spec.file.filename().string();
    if (name.ends_with(".run.sh") || name.ends_with(".run.py"))
    {
        name.resize(name.size() - 7);
    }
    if (name.empty())
    {
        name = "run";
    }

    const auto now = chrono::system_clock::now();
    const auto time = chrono::system_clock::to_time_t(now);
    tm         parts {};
    platform::localTime(time, parts);
    char buffer[32] {};
#ifdef _WIN32
    // ':' is not allowed in a Windows directory name.
    strftime(buffer, sizeof(buffer), "%y-%m-%d-%H-%M", &parts);
#else
    strftime(buffer, sizeof(buffer), "%y-%m-%d-%H:%M", &parts);
#endif

    return (resultsBaseDirectory() / "raw" / env / broker / version / name / buffer).string();
}

fs::path newestRunDirectory(const RunSpec& spec)
{
    auto directory = fs::path(runOutputDirectory(spec)).parent_path();
    error_code error;
    if (!fs::is_directory(directory, error))
    {
        return {};
    }

    fs::path newest;
    fs::file_time_type newestTime {};
    for (const auto& entry: fs::directory_iterator(directory, error))
    {
        if (!entry.is_directory(error))
        {
            continue;
        }
        const auto written = entry.last_write_time(error);
        if (error || (!newest.empty() && written <= newestTime))
        {
            continue;
        }
        newest = entry.path();
        newestTime = written;
    }
    return newest;
}

string sshTarget(const string& server, const string& sshUser)
{
    if (sshUser.empty())
    {
        return server;
    }
    return sshUser + "@" + server;
}

string displayPath(const fs::path& path)
{
    if (path.empty())
    {
        return {};
    }
    error_code error;
    const auto absolute = fs::absolute(path, error);
    if (error)
    {
        return path.string();
    }
    const auto base = fs::absolute(loadTestDirectory(), error);
    if (error)
    {
        return path.string();
    }
    const auto relative = absolute.lexically_relative(base);
    if (relative.empty() || relative.generic_string().starts_with(".."))
    {
        return path.string();
    }
    return relative.string();
}

fs::path resolveRunPath(const fs::path& path)
{
    if (path.empty() || path.is_absolute())
    {
        return path;
    }
    return runDirectory() / path;
}

fs::path runDirectory()
{
    const auto   directory = xmq::scn::ServerSettings::userScenarioDirectory();
    error_code   error;
    fs::create_directories(directory, error);
    return directory;
}

RunTargetSettings loadRunTargetSettings(const string& profile)
{
    const auto file = xmq::scn::ServerSettings::settingsFile();
    const auto settings = xmq::scn::ServerSettings::load(file, profile);
    auto required = [&settings, &file](const string& name) -> string
    {
        const auto found = settings.find(name);
        if (found == settings.end())
        {
            throw sptk::Exception(file.string() + ": " + name + " is missing; set it in xmq_runner (F6 Settings)");
        }
        return found->second;
    };
    RunTargetSettings target;
    const auto broker = xmq::scn::ServerSettings::parseServerUri(required("PRIMARY_BROKER"));
    target.server = broker.hostname;
    target.sshUser = settings.count("PRIMARY_SSH_USER") ? settings.at("PRIMARY_SSH_USER") : string {};
    target.port = broker.port;
    target.brokerUser = broker.username;
    target.brokerPassword = broker.password;
    try
    {
        const auto tls = xmq::scn::ServerSettings::parseServerUri(required("PRIMARY_BROKER_TLS"));
        target.tlsPort = tls.port;
    }
    catch (const sptk::Exception& e)
    {
        throw sptk::Exception(file.string() + ": PRIMARY_BROKER_TLS: " + e.message());
    }
    target.nic = required("CLIENT_NIC");
    target.subnet = required("CLIENT_SUBNET");
    target.firstOctet = required("CLIENT_FIRST");
    target.count = required("CLIENT_COUNT");
    return target;
}

void applyRunTargetSettings(RunSpec& spec)
{
    const auto target = loadRunTargetSettings(spec.profile);
    spec.server = target.server;
    spec.sshUser = target.sshUser;
    spec.brokerUser = target.brokerUser;
    spec.brokerPassword = target.brokerPassword;
    spec.brokerPort = target.port;
    spec.brokerTlsPort = target.tlsPort;
    spec.nic = target.nic;
    spec.subnet = target.subnet;
    spec.firstOctet = target.firstOctet;
    spec.count = target.count;
    spec.env = resultEnvironment();
}

string resultEnvironment()
{
    const char* value = getenv("XMQ_ENV");
    if (value == nullptr || *value == '\0')
    {
        return "Bench";
    }
    return value;
}

fs::path resultsBaseDirectory()
{
    return platform::homeDirectory() / "xmq_runner" / "results";
}

fs::path resultsDirectoryForEnv(const string& environment)
{
    return resultsBaseDirectory() / (environment.empty() ? string("Bench") : environment);
}

fs::path resultsDirectory()
{
    return resultsDirectoryForEnv(resultEnvironment());
}

fs::path defaultRunFile(const RunSpec& spec)
{
    (void)spec;
    return runDirectory() / (stamp() + ".run.py");
}

string toScript(const RunSpec& spec)
{
    ostringstream text;
    text << "#!/usr/bin/env python3\n"
         << "# XMQ stand run file, written by `xmq_runner --edit`. It is a script, not a config\n"
         << "# format: everything below is the invocation stand_run.py would get from a person, one\n"
         << "# flag per line, so editing a line is the whole edit and running this file is the whole\n"
         << "# run. The broker, credentials and client source addresses come from\n"
         << "# ~/.config/xmq/xmq_runner/xmq_scn.settings (xmq_runner F6 Settings); the environment\n"
         << "# name comes from XMQ_ENV (Bench when unset).\n"
         << "#\n"
         << "#   ./" << spec.file.filename().string() << "                 run it in a window (or under screen)\n"
         << "#   ./" << spec.file.filename().string() << " --broker X --version Y   the same, naming the broker\n"
         << "#   xmq_runner --run <this file>   watch it, and start or stop it\n"
         << "#   from another window; the broker settings come from Settings.\n"
         << "#\n"
         << "# The broker and its version are not in this file: xmq_runner asks for them when the run\n"
         << "# starts, and a hand run passes them as the two arguments above.\n"
         << "#\n"
         << "# Everything is one list element, so a value like a password needs no shell quoting.\n"
         << "# The exit status of this file is the exit status of the run.\n"
         << "import os\n"
         << "import shutil\n"
         << "import subprocess\n"
         << "import sys\n"
         << "\n"
         << "def stand_run_script():\n"
         << "    here = os.path.dirname(os.path.abspath(__file__))\n"
         << "    candidates = [os.environ.get('XMQ_RUNNER_PACKAGE_DIR', ''), here,\n"
         << "                  os.path.join(here, '..', 'share', 'xmq', 'xmq_runner'),\n"
         << "                  os.path.join(here, '..', 'share', 'xmq')]\n"
         << "    for directory in candidates:\n"
         << "        if directory:\n"
         << "            path = os.path.join(directory, 'stand_run.py')\n"
         << "            if os.path.isfile(path):\n"
         << "                return path\n"
         << "    runner = shutil.which('xmq_runner')\n"
         << "    if runner:\n"
         << "        prefix = os.path.dirname(os.path.dirname(os.path.realpath(runner)))\n"
         << "        for sub in ('share/xmq/xmq_runner', 'share/xmq', 'etc/xmq_runner', 'lib/xmq'):\n"
         << "            path = os.path.join(prefix, sub, 'stand_run.py')\n"
         << "            if os.path.isfile(path):\n"
         << "                return path\n"
         << "    return os.path.join(here, 'stand_run.py')\n"
         << "\n";
    if (!spec.scenarios.empty())
    {
        text << "# Scenarios to run, in order: the names stand_run.py resolves in the user\n"
             << "# directory and then next to its own script. Edit this list to change the set;\n"
             << "# xmq_runner --edit shows the same choices as a checklist.\n"
             << "scenarios = [";
        for (size_t at = 0; at < spec.scenarios.size(); ++at)
        {
            text << (at == 0 ? "\n    " : ",\n    ") << pyQuote(spec.scenarios[at]);
        }
        text << ",\n]\n\n";
    }
    text << "script = stand_run_script()\n"
         << "arguments = [\n"
         << "    \"stand_run.py\",\n"
         << "    " << (spec.restartBroker ? "\"--managed-profile\"" : "\"--existing-broker\"") << ",\n";
    if (!spec.profile.empty())
    {
        text << "    \"--profile\", " << pyQuote(spec.profile) << ",\n";
    }
    if (!spec.settle.empty() && spec.settle != "0")
    {
        text << "    \"--settle\", " << pyQuote(spec.settle) << ",\n";
    }
    if (!spec.scenarios.empty())
    {
        text << "    \"--set\", \"|\".join(scenarios),\n";
    }
    if (!spec.note.empty())
    {
        text << "    \"--note\", " << pyQuote(spec.note) << ",\n";
    }
    if (spec.fileResults)
    {
        text << "    \"--file\",\n";
    }
    if (spec.keepOtherBrokers)
    {
        text << "    \"--keep-other-brokers\",\n";
    }
    if (spec.skipPreflight)
    {
        text << "    \"--skip-preflight\",\n";
    }
    text << "] + sys.argv[1:]\n"
         << "if sys.platform.startswith('win'):\n"
         << "    # os.execv cannot start a .py file directly on Windows and loses redirected handles there;\n"
         << "    # run it through this interpreter as a child and propagate its exit status.\n"
         << "    sys.exit(subprocess.call([sys.executable, script] + arguments[1:]))\n"
         << "else:\n"
         << "    os.execv(script, arguments)\n";
    return text.str();
}

bool fromScript(const fs::path& file, RunSpec& spec)
{
    // A directory opens as a stream on Linux and reads as an empty file, which would look like a
    // run file with no settings - and then a save would try to write over the directory.
    error_code error;
    if (!fs::is_regular_file(file, error))
    {
        return false;
    }
    ifstream input(file);
    if (!input)
    {
        return false;
    }

    // The extension is not authoritative: a run file saved years ago as .run.sh was rewritten as
    // a Python exec list, and splitting that list as shell turns "--set", into "--set," - the
    // scenario set then silently falls back to the default. Sniff the content instead.
    const string text((istreambuf_iterator<char>(input)), istreambuf_iterator<char>());
    const bool python = file.filename().string().ends_with(".run.py") ||
                        text.find("os.execv(") != string::npos;
    vector<string> arguments;
    bool           scenarioArray = false;
    // Reads one double-quoted literal at `at`, unescaping \n, \t, \r and \<char>, and returns the
    // value with the position just past its closing quote. Both the scenarios array and the exec
    // list hold literals and must be read the same way.
    const auto readLiteral = [&text](size_t at, size_t limit) -> std::pair<string, size_t>
    {
        string value;
        for (++at; at < limit && text[at] != '"'; ++at)
        {
            if (text[at] == '\\' && at + 1 < limit)
            {
                const char escaped = text[++at];
                switch (escaped)
                {
                case 'n':  value += '\n'; break;
                case 't':  value += '\t'; break;
                case 'r':  value += '\r'; break;
                default:   value += escaped; break;
                }
            }
            else
            {
                value += text[at];
            }
        }
        return {value, at + 1};
    };
    if (python)
    {
        // The scenarios are read from their own `scenarios = [...]` array, before `os.execv(`,
        // which the literal scanner below starts from: the array is not part of the exec list. A
        // run file with no array is the older shape and keeps its "--set" path.
        const auto arrayStart = text.find("scenarios = [");
        scenarioArray = arrayStart != string::npos;
        if (scenarioArray)
        {
            // The array ends at the first ']' that is not inside a quoted literal, so a scenario
            // name could hold a bracket without ending the scan early.
            size_t  arrayEnd = string::npos;
            bool    inLiteral = false;
            for (size_t at = arrayStart; at < text.size(); ++at)
            {
                const auto character = text[at];
                if (inLiteral)
                {
                    if (character == '\\')
                    {
                        ++at;
                    }
                    else if (character == '"')
                    {
                        inLiteral = false;
                    }
                    continue;
                }
                if (character == '"')
                {
                    inLiteral = true;
                }
                else if (character == ']')
                {
                    arrayEnd = at;
                    break;
                }
            }
            for (size_t at = arrayStart; arrayEnd != string::npos && at + 1 < arrayEnd; ++at)
            {
                if (text[at] != '"')
                {
                    continue;
                }
                const auto [value, next] = readLiteral(at, arrayEnd);
                if (!value.empty())
                {
                    spec.scenarios.push_back(value);
                }
                at = next;
            }
        }
        // The Python run file spells every element of the exec list as its own double-quoted
        // literal, in order; the header comments avoid the character so nothing else matches. New
        // files keep the list in `arguments = [`; older ones call `os.execv(` directly. The scan
        // starts there so the scenarios array above is not read as arguments. An element may be a
        // composition - `"|".join(scenarios)` - which is skipped whole, balanced parentheses and
        // inner literals included: the array already carries those names.
        auto execStart = text.find("arguments = [");
        if (execStart == string::npos)
        {
            execStart = text.find("os.execv(");
        }
        for (size_t at = execStart == string::npos ? 0 : execStart; at < text.size(); ++at)
        {
            if (text[at] != '"')
            {
                continue;
            }
            const auto [value, next] = readLiteral(at, text.size());
            if (next < text.size() && text.compare(next, 5, ".join") == 0)
            {
                size_t stop = next + 5;
                while (stop < text.size() && text[stop] != '(')
                {
                    ++stop;
                }
                if (stop < text.size())
                {
                    size_t depth = 0;
                    while (stop < text.size())
                    {
                        const auto character = text[stop];
                        if (character == '"')
                        {
                            const auto [ignored, inner] = readLiteral(stop, text.size());
                            (void) ignored;
                            stop = inner;
                            continue;
                        }
                        if (character == '(')
                        {
                            ++depth;
                        }
                        else if (character == ')')
                        {
                            --depth;
                            if (depth == 0)
                            {
                                break;
                            }
                        }
                        ++stop;
                    }
                }
                // Leave the for-loop's ++at on the character just past the closing ')'.
                at = stop;
                continue;
            }
            arguments.push_back(value);
            at = next;
        }
    }
    else
    {
        istringstream lines(text);
        string line;
        while (getline(lines, line))
        {
            const auto first = line.find_first_not_of(" \t");
            if (first == string::npos || line[first] == '#')
            {
                continue;
            }
            // A trailing backslash continues the command; the split only needs the words either way.
            for (const auto& word: splitWords(line))
            {
                arguments.push_back(unquote(word));
            }
        }
    }

    const auto valueAfter = [&arguments](const size_t index) -> string
    {
        return index + 1 < arguments.size() ? arguments[index + 1] : string {};
    };

    for (size_t at = 0; at < arguments.size(); ++at)
    {
        const auto& argument = arguments[at];
        if (argument == "--version")
        {
            spec.version = valueAfter(at);
        }
        else if (argument == "--broker")
        {
            spec.broker = valueAfter(at);
        }
        else if (argument == "--set")
        {
            // A run file written by this program carries the names in its own scenarios array and
            // passes them to stand_run.py as `"|".join(scenarios)`; the scanner above skipped that
            // composition and the array is the set, so this flag is not read again. A hand-written
            // file without the array may carry a joined list here; a value with '|' is split into
            // scenarios, extension dropped.
            if (scenarioArray)
            {
                continue;
            }
            const auto value = valueAfter(at);
            if (value.find('|') == string::npos)
            {
                if (value.ends_with(".scn"))
                {
                    spec.scenarios.push_back(value.substr(0, value.size() - 4));
                }
            }
            else
            {
                size_t start = 0;
                while (start <= value.size())
                {
                    const auto bar = value.find('|', start);
                    auto       name = value.substr(start, bar == string::npos ? string::npos : bar - start);
                    if (!name.empty() && name.ends_with(".scn"))
                    {
                        name.resize(name.size() - 4);
                    }
                    if (!name.empty())
                    {
                        spec.scenarios.push_back(name);
                    }
                    if (bar == string::npos)
                    {
                        break;
                    }
                    start = bar + 1;
                }
            }
        }
        else if (argument == "--note")
        {
            spec.note = valueAfter(at);
        }
        else if (argument == "--profile")
        {
            spec.profile = valueAfter(at);
        }
        else if (argument == "--settle")
        {
            spec.settle = valueAfter(at);
        }
        else if (argument == "--managed-profile")
        {
            spec.restartBroker = true;
        }
        else if (argument == "--file")
        {
            spec.fileResults = true;
        }
        else if (argument == "--keep-other-brokers")
        {
            spec.keepOtherBrokers = true;
        }
        else if (argument == "--skip-preflight")
        {
            spec.skipPreflight = true;
        }
    }

    spec.file = file;
    spec.env = resultEnvironment();
    try
    {
        applyRunTargetSettings(spec);
    }
    catch (const sptk::Exception&)
    {
        // Missing or malformed settings are reported when the run starts or in F6 Settings.
    }
    return true;
}

vector<string> validate(const RunSpec& spec)
{
    vector<string> problems;

    // The run-parameters form asks for the version at start; a run file deliberately omits it,
    // so --edit must not require it. Only reject a value that would be unusable once supplied.
    if (!spec.version.empty() && spec.version.find_first_of(" \t/'\"") != string::npos)
    {
        problems.push_back("--version cannot contain spaces or quotes");
    }

    if (!spec.settle.empty() && spec.settle != "0")
    {
        if (spec.settle.find_first_not_of("0123456789") != string::npos || spec.settle.size() > 9)
        {
            problems.push_back("Wait after scenario: '" + spec.settle + "' is not a non-negative number of seconds");
        }
    }

    const auto environment = resultEnvironment();
    if (environment.empty() || environment.find_first_of("/\\") != string::npos || environment == "." ||
        environment == "..")
    {
        problems.push_back("XMQ_ENV: value '" + environment + "' is not a valid environment name");
    }

    if (!spec.scenarios.empty())
    {
        error_code error;
        for (const auto& name: spec.scenarios)
        {
            if (name.empty())
            {
                problems.push_back("an empty scenario name in the list");
                continue;
            }
            const auto scenarioPath = resolveScenarioPath(name);
            if (!fs::is_regular_file(scenarioPath, error))
            {
                problems.push_back("scenario not found: " + scenarioPath.string());
            }
        }
    }
    else
    {
        problems.push_back("no scenarios selected: choose at least one scenario");
    }

    if (spec.file.empty())
    {
        problems.push_back("run file is empty: give it a path, e.g. runs/1.1.2-bench.run.py");
    }
    else if (error_code error; fs::is_directory(spec.file, error))
    {
        problems.push_back("run file is a directory: " + spec.file.string() + " - give it a file name");
    }
    return problems;
}

} // namespace stand
