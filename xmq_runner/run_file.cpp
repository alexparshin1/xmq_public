#include "run_file.h"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <iterator>
#include <optional>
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
    localtime_r(&time, &parts);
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
    const auto self = fs::read_symlink("/proc/self/exe", error);
    if (!error && !self.empty())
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

vector<string> availableScenarioSets()
{
    vector<string> sets;
    error_code     error;
    const auto     directory = loadTestDirectory();
    for (const auto& entry: fs::directory_iterator(directory, error))
    {
        const auto name = entry.path().filename().string();
        if (entry.is_regular_file(error) && name.starts_with("Scenario-Set-") && name.ends_with(".txt"))
        {
            sets.push_back(name);
        }
    }
    sort(sets.begin(), sets.end());
    return sets;
}

vector<string> availableScenarios()
{
    vector<string> scenarios;
    error_code     error;
    const auto     directory = loadTestDirectory();
    for (const auto& entry: fs::directory_iterator(directory, error))
    {
        const auto name = entry.path().filename().string();
        if (entry.is_regular_file(error) && name.ends_with(".json"))
        {
            scenarios.push_back(name.substr(0, name.size() - 5));
        }
    }
    sort(scenarios.begin(), scenarios.end());
    return scenarios;
}

vector<string> scenariosOfSet(const string& setFile)
{
    vector<string> names;
    error_code     error;
    const auto     path = fs::path(setFile).is_absolute() ? fs::path(setFile)
                                                          : loadTestDirectory() / setFile;
    ifstream input(path);
    if (!input)
    {
        return names;
    }
    string line;
    while (getline(input, line))
    {
        // Like run_scenario_set.py: '#' starts a comment wherever it appears and the first field
        // of the rest of the line is the scenario.
        if (const auto comment = line.find('#'); comment != string::npos)
        {
            line.erase(comment);
        }
        const auto first = line.find_first_not_of(" \t\r\n");
        if (first == string::npos)
        {
            continue;
        }
        istringstream fields(line.substr(first));
        string        name;
        if (fields >> name)
        {
            names.push_back(name);
        }
    }
    return names;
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
    for (const char* envName: {"Bench", "AWS"})
    {
        const auto root = resultsDirectory() / envName;
        // Each environment gets its own error_code, so a missing results/Bench cannot read as a
        // failure of the scan of results/AWS.
        error_code rootError;
        if (!fs::is_directory(root, rootError))
        {
            continue;
        }
        error_code scanError;
        for (fs::directory_iterator broker(root, scanError), end;
             !scanError && broker != end; broker.increment(scanError))
        {
            error_code error;
            if (!broker->is_directory(error))
            {
                continue;
            }
            const auto brokerName = broker->path().filename().string();
            // An archive directory kept under an environment is not a broker: a cluster series is
            // named after a version, and its subdirectories are named after scenarios. Hence the
            // rule below, and the matching one for versions: a broker starts with a letter, a
            // version with a digit. A broker named "3rdparty" would not be listed.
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
    const auto envOrder = [](const string& env) { return env == "Bench" ? 0 : 1; };
    sort(results.begin(), results.end(), [&](const ResultInfo& a, const ResultInfo& b)
    {
        if (a.env != b.env)
        {
            return envOrder(a.env) < envOrder(b.env);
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
    const auto     directory = resultsDirectory() / "Bench" / "XMQ";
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
    const auto env = spec.env.empty() ? string("Bench") : spec.env;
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
    localtime_r(&time, &parts);
    char buffer[32] {};
    strftime(buffer, sizeof(buffer), "%y-%m-%d-%H:%M", &parts);

    return (resultsDirectory() / "raw" / env / broker / version / name / buffer).string();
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
    if (relative.empty() || relative.native().starts_with(".."))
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
    const fs::path shared {XMQ_RUNNER_STATE_DIRECTORY};
    error_code error;
    fs::create_directories(shared, error);
    return shared;
}

fs::path resultsDirectory()
{
    return runDirectory() / "results";
}

fs::path defaultRunFile(const RunSpec& spec)
{
    (void)spec;
    return runDirectory() / (stamp() + ".run.py");
}

string toScript(const RunSpec& spec)
{
    const auto script = loadTestDirectory() / "stand_run.py";

    ostringstream text;
    text << "#!/usr/bin/env python3\n"
         << "# XMQ stand run file, written by `xmq_runner --edit`. It is a script, not a config\n"
         << "# format: everything below is the invocation stand_run.py would get from a person, one\n"
         << "# flag per line, so editing a line is the whole edit and running this file is the whole\n"
         << "# run. stand_run.py still decides what a set is, where the record goes and what its\n"
         << "# version line says.\n"
         << "#\n"
         << "#   ./" << spec.file.filename().string() << "                 run it in a window (or under screen)\n"
         << "#   ./" << spec.file.filename().string() << " --broker X --version Y   the same, naming the broker\n"
         << "#   xmq_runner --run <this file>   watch it, and start or stop it\n"
         << "#   from another window; the broker " << spec.server << " comes from the file.\n"
         << "#\n"
         << "# The broker and its version are not in this file: xmq_runner asks for them when the run\n"
         << "# starts, and a hand run passes them as the two arguments above.\n"
         << "#\n"
         << "# Everything is one list element, so a value like the password needs no shell quoting.\n"
         << "# The exit status of this file is the exit status of the run.\n"
         << "import os\n"
         << "import sys\n"
         << "\n";
    if (!spec.scenarios.empty())
    {
        // The scenarios are the set: a Python array the file keeps readable and editable, passed to
        // stand_run.py as one --set value of names joined by '|', each resolved to <name>.json.
        text << "# Scenarios to run, in order: the names stand_run.py resolves to <name>.json next\n"
             << "# to its own script. Edit this list to change the set; xmq_runner --edit shows the\n"
             << "# same choices as a checklist.\n"
             << "scenarios = [";
        for (size_t at = 0; at < spec.scenarios.size(); ++at)
        {
            text << (at == 0 ? "\n    " : ",\n    ") << pyQuote(spec.scenarios[at]);
        }
        text << ",\n]\n\n";
    }
    text << "os.execv(" << pyQuote(script.string()) << ", [\n"
         << "    \"stand_run.py\",\n"
         << "    " << (spec.restartBroker ? "\"--managed-profile\"" : "\"--existing-broker\"") << ",\n"
         << "    \"--results-dir\", " << pyQuote(resultsDirectory().string()) << ",\n"
         << "    \"--env\", " << pyQuote(spec.env.empty() ? "Bench" : spec.env) << ",\n";
    if (!spec.scenarios.empty())
    {
        text << "    \"--set\", \"|\".join(scenarios),\n";
    }
    else
    {
        // The old shape, kept for a run file that names a Scenario-Set-*.txt file: stand_run.py
        // resolves --set against the current directory, not its own, so the file names it in full.
        const auto setPath = fs::path(spec.setFile).is_absolute() ? fs::path(spec.setFile)
                                                                  : loadTestDirectory() / spec.setFile;
        text << "    \"--set\", " << pyQuote(setPath.string()) << ",\n";
    }
    text << "    \"--server\", " << pyQuote(spec.server) << ",\n"
         << "    \"--user\", " << pyQuote(spec.brokerUser) << ",\n"
         << "    \"--password\", " << pyQuote(spec.brokerPassword) << ",\n"
         << "    \"--nic\", " << pyQuote(spec.nic) << ",\n"
         << "    \"--subnet\", " << pyQuote(spec.subnet) << ",\n"
         << "    \"--first\", " << pyQuote(spec.firstOctet) << ",\n"
         << "    \"--count\", " << pyQuote(spec.count);
    if (!spec.benchDir.empty())
    {
        text << ",\n    \"--bench-dir\", " << pyQuote(spec.benchDir);
    }
    if (!spec.out.empty())
    {
        text << ",\n    \"--out\", " << pyQuote(spec.out);
    }
    if (!spec.note.empty())
    {
        text << ",\n    \"--note\", " << pyQuote(spec.note);
    }
    if (spec.fileResults)
    {
        text << ",\n    \"--file\"";
    }
    if (spec.keepOtherBrokers)
    {
        text << ",\n    \"--keep-other-brokers\"";
    }
    if (spec.skipPreflight)
    {
        text << ",\n    \"--skip-preflight\"";
    }
    text << ",\n] + sys.argv[1:])\n";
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
        // literal, in order; the header comments avoid the character so nothing else matches. The
        // scan starts at `os.execv(` so the scenarios array above is not read as arguments. An
        // element may be a composition - `"|".join(scenarios)` - which is skipped whole, balanced
        // parentheses and inner literals included: the array already carries those names.
        const auto execStart = text.find("os.execv(");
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
            // file without the array may name a Scenario-Set-*.txt file or a joined list here; a
            // value with '|' is split into scenarios, extension dropped.
            if (scenarioArray)
            {
                continue;
            }
            const auto value = valueAfter(at);
            if (value.find('|') == string::npos)
            {
                if (value.ends_with(".json"))
                {
                    // A single scenario chosen by file name: a list of one, not a set file.
                    spec.scenarios.push_back(value.substr(0, value.size() - 5));
                }
                else
                {
                    spec.setFile = value;
                }
            }
            else
            {
                // The list shape: keep the names as scenarios, extension dropped.
                size_t start = 0;
                while (start <= value.size())
                {
                    const auto bar = value.find('|', start);
                    auto       name = value.substr(start, bar == string::npos ? string::npos : bar - start);
                    if (!name.empty() && name.ends_with(".json"))
                    {
                        name.resize(name.size() - 5);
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
        else if (argument == "--server")
        {
            spec.server = valueAfter(at);
        }
        else if (argument == "--user")
        {
            spec.brokerUser = valueAfter(at);
        }
        else if (argument == "--password")
        {
            spec.brokerPassword = valueAfter(at);
        }
        else if (argument == "--nic")
        {
            spec.nic = valueAfter(at);
        }
        else if (argument == "--subnet")
        {
            spec.subnet = valueAfter(at);
        }
        else if (argument == "--first")
        {
            spec.firstOctet = valueAfter(at);
        }
        else if (argument == "--count")
        {
            spec.count = valueAfter(at);
        }
        else if (argument == "--bench-dir")
        {
            spec.benchDir = valueAfter(at);
        }
        else if (argument == "--env")
        {
            spec.env = valueAfter(at);
        }
        else if (argument == "--out")
        {
            spec.out = valueAfter(at);
        }
        else if (argument == "--note")
        {
            spec.note = valueAfter(at);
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

    if (!spec.env.empty() && spec.env != "Bench" && spec.env != "AWS")
    {
        problems.push_back("--env is Bench or AWS: they are different instruments and a record cannot belong to both");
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
            const auto scenarioPath = loadTestDirectory() / (name + ".json");
            if (!fs::is_regular_file(scenarioPath, error))
            {
                problems.push_back("scenario not found: " + scenarioPath.string());
            }
        }
    }
    else if (spec.setFile.empty())
    {
        problems.push_back("no scenarios selected: choose at least one scenario");
    }
    else
    {
        error_code error;
        const auto setPath = fs::path(spec.setFile).is_absolute() ? fs::path(spec.setFile)
                                                                  : loadTestDirectory() / spec.setFile;
        if (!fs::is_regular_file(setPath, error))
        {
            problems.push_back("scenario set not found: " + setPath.string());
        }
    }

    if (spec.server.empty())
    {
        problems.push_back("--server is required");
    }
    if (spec.count.empty() || spec.count.find_first_not_of("0123456789") != string::npos)
    {
        problems.push_back("--count must be a number");
    }
    if (spec.firstOctet.empty() || spec.firstOctet.find_first_not_of("0123456789") != string::npos)
    {
        problems.push_back("--first must be a number");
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
