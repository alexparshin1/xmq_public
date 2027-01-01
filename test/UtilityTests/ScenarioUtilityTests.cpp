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

#include "scenario/ScenarioEngine.h"
#include "scenario/ServerSettings.h"
#include "service/CTestScenario.h"
#include "utilities/Scenario.h"
#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <gtest/gtest.h>

using namespace std;
using namespace sptk;
using namespace xmq;

using xmq::scn::ServerSettings;

namespace {

// Restores the process current directory on scope exit, so one test's chdir() can't affect another.
class CurrentDirectoryGuard
{
public:
    explicit CurrentDirectoryGuard(const filesystem::path& newDirectory)
    {
        filesystem::current_path(newDirectory);
    }

    ~CurrentDirectoryGuard()
    {
        filesystem::current_path(m_previousDirectory);
    }

    CurrentDirectoryGuard(const CurrentDirectoryGuard&) = delete;
    CurrentDirectoryGuard& operator=(const CurrentDirectoryGuard&) = delete;

private:
    filesystem::path m_previousDirectory = filesystem::current_path();
};

// The environment setters the tests need. MSVC has no setenv()/unsetenv(); _putenv_s() sets an
// empty string, which removes the variable - the same effect unsetenv() has on POSIX.
#ifdef _WIN32
void setTestEnvironmentVariable(const string& name, const string& value)
{
    _putenv_s(name.c_str(), value.c_str());
}

void removeTestEnvironmentVariable(const string& name)
{
    _putenv_s(name.c_str(), "");
}
#else
void setTestEnvironmentVariable(const string& name, const string& value)
{
    ::setenv(name.c_str(), value.c_str(), 1);
}

void removeTestEnvironmentVariable(const string& name)
{
    ::unsetenv(name.c_str());
}
#endif

// Restores an environment variable on scope exit, even when an ASSERT_* returns early.
class EnvironmentVariableGuard
{
public:
    explicit EnvironmentVariableGuard(const char* name)
        : m_name(name)
    {
        if (const char* value = getenv(name))
        {
            m_saved = string(value);
        }
    }

    ~EnvironmentVariableGuard()
    {
        if (m_saved.has_value())
        {
            setTestEnvironmentVariable(m_name, *m_saved);
        }
        else
        {
            removeTestEnvironmentVariable(m_name);
        }
    }

    EnvironmentVariableGuard(const EnvironmentVariableGuard&) = delete;
    EnvironmentVariableGuard& operator=(const EnvironmentVariableGuard&) = delete;

private:
    string m_name;
    optional<string> m_saved;
};

filesystem::path makeEmptyTempDirectory(const string& name)
{
    auto dir = filesystem::temp_directory_path() / ("xmq_scenario_utility_tests_" + name);
    filesystem::remove_all(dir);
    filesystem::create_directories(dir);
    return dir;
}

void writeFile(const filesystem::path& path)
{
    filesystem::create_directories(path.parent_path());
    ofstream(path) << "{}";
}

// A CTestScenario pre-loaded with sentinel values, so tests can tell an override
// apart from a field that was simply left at its zero-initialized default.
CTestScenario presetScenario()
{
    CTestScenario scenario;
    scenario.m_server.m_hostname = "preset-host";
    scenario.m_server.m_port = 9999;
    scenario.m_server.m_username = "preset-user";
    scenario.m_server.m_password = "preset-password";
    scenario.m_parameters.m_payload_size = 111;
    scenario.m_parameters.m_publish_rate = 222;
    scenario.m_parameters.m_message_count = 333;
    scenario.m_parameters.m_duration_sec = 444;
    scenario.m_parameters.m_connection_rate = 555;
    scenario.m_parameters.m_keep_alive_sec = 666;
    scenario.m_publishers.m_qos = 2;
    scenario.m_subscribers.m_qos = 2;
    scenario.m_publishers.m_protocol_version = 4;
    scenario.m_subscribers.m_protocol_version = 4;
    scenario.m_publishers.m_id_prefix = "preset-publisher-";
    scenario.m_subscribers.m_id_prefix = "preset-subscriber-";
    return scenario;
}

} // namespace

/**
 * Every command-line override maps onto the expected scenario field.
 */
TEST(ScenarioUtilityTests, OverrideScenarioParametersAppliesAllOverrides)
{
    const Scenario scenario({"xmq_scn",
                             "--host", "10.0.0.5",
                             "--port", "1885",
                             "--username", "bob",
                             "--password", "secret",
                             "--payload-size", "64",
                             "--publish-rate", "500",
                             "--publish-count", "1000",
                             "--duration", "30",
                             "--connection-rate", "200",
                             "--keep-alive", "45",
                             "--qos", "1",
                             "--protocol-version", "5",
                             "--id-prefix", "host1-"});

    auto testScenario = presetScenario();
    scenario.overrideScenarioParameters(testScenario);

    EXPECT_EQ(testScenario.m_server.m_hostname.asString(), "10.0.0.5");
    EXPECT_EQ(testScenario.m_server.m_port.asInteger(), 1885);
    EXPECT_EQ(testScenario.m_server.m_username.asString(), "bob");
    EXPECT_EQ(testScenario.m_server.m_password.asString(), "secret");
    EXPECT_EQ(testScenario.m_parameters.m_payload_size.asInteger(), 64);
    EXPECT_EQ(testScenario.m_parameters.m_publish_rate.asInteger(), 500);
    EXPECT_EQ(testScenario.m_parameters.m_message_count.asInteger(), 1000);
    EXPECT_EQ(testScenario.m_parameters.m_duration_sec.asInteger(), 30);
    EXPECT_EQ(testScenario.m_parameters.m_connection_rate.asInteger(), 200);
    EXPECT_EQ(testScenario.m_parameters.m_keep_alive_sec.asInteger(), 45);
    EXPECT_EQ(testScenario.m_publishers.m_qos.asInteger(), 1);
    EXPECT_EQ(testScenario.m_subscribers.m_qos.asInteger(), 1);
    EXPECT_EQ(testScenario.m_publishers.m_protocol_version.asInteger(), 5);
    EXPECT_EQ(testScenario.m_subscribers.m_protocol_version.asInteger(), 5);
    EXPECT_EQ(testScenario.m_publishers.m_id_prefix.asString(), "host1-preset-publisher-");
    EXPECT_EQ(testScenario.m_subscribers.m_id_prefix.asString(), "host1-preset-subscriber-");
}

/**
 * Regression test: with no overrides on the command line, every scenario-file value must
 * survive untouched. This is the bug that was fixed earlier - sptk::CommandLine stores
 * parameter defaults (e.g. host=localhost, qos=0) in the same map as parsed values, so a
 * naive hasOption() check would silently overwrite scenario-file values with those defaults.
 */
TEST(ScenarioUtilityTests, OverrideScenarioParametersLeavesScenarioUntouchedWithoutOverrides)
{
    const Scenario scenario({"xmq_scn", "--disable-clean-session"});

    auto original = presetScenario();
    auto testScenario = original;
    scenario.overrideScenarioParameters(testScenario);

    EXPECT_EQ(testScenario.m_server.m_hostname.asString(), original.m_server.m_hostname.asString());
    EXPECT_EQ(testScenario.m_server.m_port.asInteger(), original.m_server.m_port.asInteger());
    EXPECT_EQ(testScenario.m_server.m_username.asString(), original.m_server.m_username.asString());
    EXPECT_EQ(testScenario.m_server.m_password.asString(), original.m_server.m_password.asString());
    EXPECT_EQ(testScenario.m_parameters.m_payload_size.asInteger(), original.m_parameters.m_payload_size.asInteger());
    EXPECT_EQ(testScenario.m_parameters.m_publish_rate.asInteger(), original.m_parameters.m_publish_rate.asInteger());
    EXPECT_EQ(testScenario.m_parameters.m_message_count.asInteger(), original.m_parameters.m_message_count.asInteger());
    EXPECT_EQ(testScenario.m_parameters.m_duration_sec.asInteger(), original.m_parameters.m_duration_sec.asInteger());
    EXPECT_EQ(testScenario.m_parameters.m_connection_rate.asInteger(), original.m_parameters.m_connection_rate.asInteger());
    EXPECT_EQ(testScenario.m_parameters.m_keep_alive_sec.asInteger(), original.m_parameters.m_keep_alive_sec.asInteger());
    EXPECT_EQ(testScenario.m_publishers.m_qos.asInteger(), original.m_publishers.m_qos.asInteger());
    EXPECT_EQ(testScenario.m_subscribers.m_qos.asInteger(), original.m_subscribers.m_qos.asInteger());
    EXPECT_EQ(testScenario.m_publishers.m_protocol_version.asInteger(), original.m_publishers.m_protocol_version.asInteger());
    EXPECT_EQ(testScenario.m_subscribers.m_protocol_version.asInteger(), original.m_subscribers.m_protocol_version.asInteger());
    EXPECT_EQ(testScenario.m_publishers.m_id_prefix.asString(), original.m_publishers.m_id_prefix.asString());
    EXPECT_EQ(testScenario.m_subscribers.m_id_prefix.asString(), original.m_subscribers.m_id_prefix.asString());
}

/**
 * --keep-alive overrides the scenario-wide keep_alive_sec, used for both publishers and
 * subscribers since ScenarioEngine builds a single shared ConnectParameters for both groups.
 */
TEST(ScenarioUtilityTests, KeepAliveOverrideAppliesToScenarioParameters)
{
    const Scenario scenario({"xmq_scn", "--keep-alive", "300"});

    auto testScenario = presetScenario();

    scenario.overrideScenarioParameters(testScenario);

    EXPECT_EQ(testScenario.m_parameters.m_keep_alive_sec.asInteger(), 300);
}

/**
 * max_inflight_messages is a window the client must announce in CONNECT: the client library
 * sends the property only when it is told one, and a client that says nothing is given the
 * broker's own limit - HiveMQ CE enforces that and drops the connection of a client that
 * exceeds it. So xmq_scn must always end up with a concrete value, never a null one.
 */
TEST(ScenarioUtilityTests, MaxInflightGetsAValueEvenWithoutCommandLineOrScenarioFile)
{
    // "--disable-clean-session" is a no-op override that prevents the single-argument "--help"
    // substitution in PreprocessCommandLine from firing and exiting the test process.
    const Scenario scenario({"xmq_scn", "--disable-clean-session"});

    auto testScenario = presetScenario();
    EXPECT_TRUE(testScenario.m_parameters.m_max_inflight_messages.isNull());

    scenario.overrideScenarioParameters(testScenario);

    // Neither the option nor the scenario file named a window: the utility default applies.
    EXPECT_EQ(testScenario.m_parameters.m_max_inflight_messages.asInteger(), 128);
    EXPECT_FALSE(testScenario.m_parameters.m_max_inflight_messages.isNull());
}

/**
 * An explicit --max-inflight wins over the scenario file. Zero is not a request for silence:
 * like leaving the option out, it means the default, because the client announces the window
 * in CONNECT only when it is told one.
 */
TEST(ScenarioUtilityTests, MaxInflightOverrideWinsAndZeroMeansTheDefault)
{
    auto testScenario = presetScenario();
    testScenario.m_parameters.m_max_inflight_messages = 999;

    {
        const Scenario scenario({"xmq_scn", "--max-inflight", "777"});
        scenario.overrideScenarioParameters(testScenario);
        EXPECT_EQ(testScenario.m_parameters.m_max_inflight_messages.asInteger(), 777);
    }

    {
        const Scenario scenario({"xmq_scn", "--max-inflight", "0"});
        testScenario.m_parameters.m_max_inflight_messages = 999;
        scenario.overrideScenarioParameters(testScenario);
        EXPECT_EQ(testScenario.m_parameters.m_max_inflight_messages.asInteger(), 128);
    }
}

/**
 * A scenario file that names a window keeps it: the command line overrides only when typed.
 */
TEST(ScenarioUtilityTests, MaxInflightFromScenarioFileSurvivesWithoutCommandLineOverride)
{
    const Scenario scenario({"xmq_scn", "--disable-clean-session"});

    auto testScenario = presetScenario();
    testScenario.m_parameters.m_max_inflight_messages = 42;

    scenario.overrideScenarioParameters(testScenario);

    EXPECT_EQ(testScenario.m_parameters.m_max_inflight_messages.asInteger(), 42);
}

/**
 * --qos overrides both publishers and subscribers QoS together.
 */
TEST(ScenarioUtilityTests, QosOverrideAppliesToPublishersAndSubscribers)
{
    const Scenario scenario({"xmq_scn", "--qos", "2"});

    auto testScenario = presetScenario();
    testScenario.m_publishers.m_qos = 0;
    testScenario.m_subscribers.m_qos = 0;

    scenario.overrideScenarioParameters(testScenario);

    EXPECT_EQ(testScenario.m_publishers.m_qos.asInteger(), 2);
    EXPECT_EQ(testScenario.m_subscribers.m_qos.asInteger(), 2);
}

/**
 * --protocol-version overrides both publishers and subscribers protocol version together.
 */
TEST(ScenarioUtilityTests, ProtocolVersionOverrideAppliesToPublishersAndSubscribers)
{
    const Scenario scenario({"xmq_scn", "--protocol-version", "3"});

    auto testScenario = presetScenario();
    testScenario.m_publishers.m_protocol_version = 5;
    testScenario.m_subscribers.m_protocol_version = 5;

    scenario.overrideScenarioParameters(testScenario);

    EXPECT_EQ(testScenario.m_publishers.m_protocol_version.asInteger(), 3);
    EXPECT_EQ(testScenario.m_subscribers.m_protocol_version.asInteger(), 3);
}

/**
 * --id-prefix is prepended to each group's existing id_prefix, not a straight replace like every
 * other override: publishers and subscribers keep their own scenario-file prefixes so client IDs
 * stay distinguishable within a single host, while the CLI value adds a per-host tag in front of
 * both - the actual point of this option is letting the same scenario run unmodified from several
 * hosts against one broker without colliding client IDs across hosts.
 */
TEST(ScenarioUtilityTests, IdPrefixOverrideIsPrependedNotReplaced)
{
    const Scenario scenario({"xmq_scn", "--id-prefix", "host1-"});

    auto testScenario = presetScenario();
    testScenario.m_publishers.m_id_prefix = "test-publisher-";
    testScenario.m_subscribers.m_id_prefix = "test-subscriber-";

    scenario.overrideScenarioParameters(testScenario);

    EXPECT_EQ(testScenario.m_publishers.m_id_prefix.asString(), "host1-test-publisher-");
    EXPECT_EQ(testScenario.m_subscribers.m_id_prefix.asString(), "host1-test-subscriber-");
}

TEST(ScenarioUtilityTests, ResolveScenarioFileReturnsAbsolutePathAsIs)
{
    // Built from temp_directory_path() rather than spelled out as "/does/not/...": a leading slash
    // makes a path absolute on Linux, but on Windows it is only root-relative - it carries no drive
    // letter - so is_absolute() is false there and the path would not take the branch under test.
    // The path still doesn't have to exist.
    const filesystem::path absolutePath = filesystem::temp_directory_path() / "does" / "not" / "need" / "to" / "exist" / "scenario.scn";

    EXPECT_EQ(Scenario::resolveScenarioFile(absolutePath, "unused-executable-dir").string(), absolutePath.string());
}

/**
 * A relative path found in the current directory wins, without even looking at the installed
 * scenario directory (which isn't created by this test, so a fallback lookup would fail).
 */
TEST(ScenarioUtilityTests, ResolveScenarioFileFindsFileInCurrentDirectory)
{
    const auto tempDir = makeEmptyTempDirectory("cwd");
    writeFile(tempDir / "my" / "own" / "scenario.scn");

    {
        const CurrentDirectoryGuard guard(tempDir);

        const auto resolved = Scenario::resolveScenarioFile("my/own/scenario.scn", tempDir / "executable-dir-does-not-exist");

        EXPECT_EQ(resolved, filesystem::path("my") / "own" / "scenario.scn");
    }

    // Outside the guard's scope, so the current directory is no longer inside tempDir: Windows
    // refuses to remove a directory that is any process's current directory, while Linux allows it.
    filesystem::remove_all(tempDir);
}

/**
 * When not found in the current directory, fall back to the installed scenario directory
 * (${CMAKE_INSTALL_PREFIX}/share/xmq), resolved as ../share/xmq relative to the executable directory.
 */
TEST(ScenarioUtilityTests, ResolveScenarioFileFallsBackToInstalledDirectory)
{
    const auto tempDir = makeEmptyTempDirectory("installed");
    const auto executableDirectory = tempDir / "bin";
    filesystem::create_directories(executableDirectory);
    const auto installedScenarioFile = tempDir / "share" / "xmq" / "Basic" / "scenario.scn";
    writeFile(installedScenarioFile);

    // Guard against the file accidentally being found relative to the current directory too.
    const auto emptyCwd = makeEmptyTempDirectory("installed-cwd");

    {
        const CurrentDirectoryGuard guard(emptyCwd);

        const auto resolved = Scenario::resolveScenarioFile("Basic/scenario.scn", executableDirectory);

        EXPECT_TRUE(filesystem::exists(resolved));
        EXPECT_TRUE(filesystem::equivalent(resolved, installedScenarioFile));
    }

    // Removed only once the guard has restored the current directory - see the note in
    // ResolveScenarioFileFindsFileInCurrentDirectory.
    filesystem::remove_all(tempDir);
    filesystem::remove_all(emptyCwd);
}

TEST(ScenarioUtilityTests, ResolveScenarioFileThrowsWhenNotFoundAnywhere)
{
    const auto tempDir = makeEmptyTempDirectory("missing");

    {
        const CurrentDirectoryGuard guard(tempDir);

        EXPECT_THROW((void) Scenario::resolveScenarioFile("does-not-exist.scn", tempDir / "bin"), Exception);
    }

    // Removed only once the guard has restored the current directory - see the note in
    // ResolveScenarioFileFindsFileInCurrentDirectory.
    filesystem::remove_all(tempDir);
}

TEST(ScenarioUtilityTests, ResolveBindInterfacesAcceptsCommaSeparatedList)
{
    const auto addresses = Scenario::resolveBindInterfaces("10.1.1.24,10.1.1.100");

    ASSERT_EQ(addresses.size(), 2u);
    EXPECT_EQ(addresses[0], "10.1.1.24");
    EXPECT_EQ(addresses[1], "10.1.1.100");
}

TEST(ScenarioUtilityTests, ResolveBindInterfacesRejectsInvalidAddressInList)
{
    EXPECT_THROW((void) Scenario::resolveBindInterfaces("10.1.1.1,not-an-ip"), Exception);
}

/**
 * The loopback interface (127.0.0.1/8) is present on every machine that can run this
 * test suite, so it's a safe, environment-independent way to exercise mask matching.
 */
TEST(ScenarioUtilityTests, ResolveBindInterfacesMatchesLoopbackByMask)
{
    const auto addresses = Scenario::resolveBindInterfaces("127.0.0.1/8");

    ASSERT_FALSE(addresses.empty());
    EXPECT_NE(std::find(addresses.begin(), addresses.end(), String("127.0.0.1")), addresses.end());
}

TEST(ScenarioUtilityTests, ResolveBindInterfacesThrowsWhenNoInterfaceMatchesMask)
{
    // TEST-NET-1 (RFC 5737): reserved for documentation, never assigned to a real interface.
    EXPECT_THROW((void) Scenario::resolveBindInterfaces("192.0.2.1/32"), Exception);
}

TEST(ScenarioUtilityTests, ResolveBindInterfacesRejectsOutOfRangePrefixLength)
{
    EXPECT_THROW((void) Scenario::resolveBindInterfaces("10.1.1.1/99"), Exception);
}

TEST(ScenarioUtilityTests, ResolveBindInterfacesRejectsInvalidMaskAddress)
{
    EXPECT_THROW((void) Scenario::resolveBindInterfaces("not-an-ip/8"), Exception);
}

/**
 * Sub-directories of the installed scenario directory are groups; '*.scn' files directly
 * inside a group are listed, sorted, as paths that can be passed straight to --scenario.
 */
TEST(ScenarioUtilityTests, ListScenariosGroupsByImmediateSubDirectory)
{
    const auto tempDir = makeEmptyTempDirectory("list-scenarios");
    const auto executableDirectory = tempDir / "bin";
    filesystem::create_directories(executableDirectory);
    const auto scenarioDirectory = tempDir / "share" / "xmq";
    writeFile(scenarioDirectory / "Basic" / "Fan-Out.scn");
    writeFile(scenarioDirectory / "Basic" / "Connections.scn");
    writeFile(scenarioDirectory / "Enterprise" / "Fan-In.scn");

    const auto groups = Scenario::listScenarios(executableDirectory);

    ASSERT_EQ(groups.size(), 2u);

    const auto basic = groups.find("Basic");
    ASSERT_NE(basic, groups.end());
    ASSERT_EQ(basic->second.size(), 2u);
    EXPECT_EQ(basic->second[0], (filesystem::path("Basic") / "Connections.scn").string());
    EXPECT_EQ(basic->second[1], (filesystem::path("Basic") / "Fan-Out.scn").string());

    const auto enterprise = groups.find("Enterprise");
    ASSERT_NE(enterprise, groups.end());
    ASSERT_EQ(enterprise->second.size(), 1u);
    EXPECT_EQ(enterprise->second[0], (filesystem::path("Enterprise") / "Fan-In.scn").string());

    filesystem::remove_all(tempDir);
}

/**
 * Non-'.scn' files and files directly under the scenario directory (not inside a group
 * sub-directory) must not appear in the listing.
 */
TEST(ScenarioUtilityTests, ListScenariosIgnoresNonScnFilesAndTopLevelFiles)
{
    const auto tempDir = makeEmptyTempDirectory("list-scenarios-ignore");
    const auto executableDirectory = tempDir / "bin";
    filesystem::create_directories(executableDirectory);
    const auto scenarioDirectory = tempDir / "share" / "xmq";
    writeFile(scenarioDirectory / "Basic" / "Connections.scn");
    writeFile(scenarioDirectory / "Basic" / "README.txt");
    writeFile(scenarioDirectory / "Basic" / "legacy.json");
    writeFile(scenarioDirectory / "top-level.scn");

    const auto groups = Scenario::listScenarios(executableDirectory);

    ASSERT_EQ(groups.size(), 1u);
    const auto basic = groups.find("Basic");
    ASSERT_NE(basic, groups.end());
    ASSERT_EQ(basic->second.size(), 1u);
    EXPECT_EQ(filesystem::path(basic->second[0]), filesystem::path("Basic") / "Connections.scn");

    filesystem::remove_all(tempDir);
}

/**
 * When the installed scenario directory does not exist at all (e.g. running from a build
 * tree rather than an install), listScenarios() returns an empty map rather than throwing.
 */
TEST(ScenarioUtilityTests, ListScenariosReturnsEmptyWhenScenarioDirectoryIsMissing)
{
    const auto tempDir = makeEmptyTempDirectory("list-scenarios-missing");
    const auto executableDirectory = tempDir / "bin";
    filesystem::create_directories(executableDirectory);

    const auto groups = Scenario::listScenarios(executableDirectory);

    EXPECT_TRUE(groups.empty());

    filesystem::remove_all(tempDir);
}

namespace {

// Writes a scenario file, optionally giving the subscriber group a broker of its own.
filesystem::path writeScenarioFile(const filesystem::path& path, const string& subscriberServer)
{
    filesystem::create_directories(path.parent_path());
    ofstream file(path);
    file << R"({
  "name": "group-server-test",
  "type": "Point-To-Point",
  "publishers": {
    "id_prefix": "publisher-",
    "protocol_version": 5,
    "client_count": 1,
    "qos": 1,
    "clean_session": true,
    "topics": "test/topic"
  },
  "subscribers": {
    "id_prefix": "subscriber-",
    "protocol_version": 5,
    "client_count": 1,
    "qos": 1,
    "clean_session": true,
    "topics": "test/topic")"
        << subscriberServer << R"(
  },
  "server": {
    "hostname": "publisher-host",
    "port": 1883,
    "username": "user",
    "password": "secret"
  },
  "parameters": {
    "duration_sec": 1,
    "payload_size": 16,
    "publish_rate": 1
  }
})";
    return path;
}

} // namespace

/**
 * A client group may name a broker of its own, which is what lets a scenario publish to one
 * server and subscribe on another to exercise a bridge.
 */
TEST(ScenarioUtilityTests, ClientGroupCarriesItsOwnServer)
{
    const auto tempDir = makeEmptyTempDirectory("group-server");
    const auto scenarioFile = writeScenarioFile(tempDir / "bridged.scn",
                                                R"(,
    "server": {
      "hostname": "subscriber-host",
      "port": 1983,
      "username": "other",
      "password": "other-secret"
    })");

    ScenarioEngine engine;
    engine.load(scenarioFile);
    const auto& scenario = engine.scenario();

    EXPECT_EQ(scenario.m_server.m_hostname.asString(), "publisher-host");
    EXPECT_EQ(scenario.m_server.m_port.asInteger(), 1883);
    EXPECT_EQ(scenario.m_subscribers.m_server.m_hostname.asString(), "subscriber-host");
    EXPECT_EQ(scenario.m_subscribers.m_server.m_port.asInteger(), 1983);
    EXPECT_EQ(scenario.m_subscribers.m_server.m_username.asString(), "other");

    filesystem::remove_all(tempDir);
}

/**
 * The group server is optional: a scenario written without one leaves it empty, and the
 * engine then sends that group to the scenario's own server.
 */
TEST(ScenarioUtilityTests, ClientGroupWithoutServerLeavesItEmpty)
{
    const auto tempDir = makeEmptyTempDirectory("group-server-absent");
    const auto scenarioFile = writeScenarioFile(tempDir / "plain.scn", "");

    ScenarioEngine engine;
    engine.load(scenarioFile);
    const auto& scenario = engine.scenario();

    EXPECT_EQ(scenario.m_server.m_hostname.asString(), "publisher-host");
    EXPECT_TRUE(scenario.m_subscribers.m_server.m_hostname.asString().empty());

    filesystem::remove_all(tempDir);
}
TEST(ScenarioNamespaces, PrefixesFiltersAndPreservesSharedSyntax)
{
    EXPECT_EQ("host:uuid/topic/1000", ScenarioEngine::namespaceTopic("topic/1000", "host:uuid"));
    EXPECT_EQ("host:uuid/#", ScenarioEngine::namespaceTopic("#", "host:uuid"));
    EXPECT_EQ("host:uuid/topic/+", ScenarioEngine::namespaceTopic("topic/+", "host:uuid"));
    EXPECT_EQ("$share/host:uuid:group/host:uuid/topic/#",
              ScenarioEngine::namespaceTopic("$share/group/topic/#", "host:uuid"));
    EXPECT_THROW(ScenarioEngine::namespaceTopic("$share/group", "host:uuid"), std::invalid_argument);
}

TEST(ScenarioNamespaces, NamespaceIsStableWithinProcess)
{
    ScenarioEngine first;
    ScenarioEngine second;
    first.enableTopicNamespace();
    second.enableTopicNamespace();
    EXPECT_EQ(first.topicNamespace(), second.topicNamespace());
    EXPECT_NE(string::npos, first.topicNamespace().find(':'));
    EXPECT_GE(first.topicNamespace().size(), 38U);
    const auto original = first.topicNamespace();
    first.enableTopicNamespace();
    EXPECT_EQ(original, first.topicNamespace());
}

TEST(ScenarioUtilityTests, PersistenceModeIsParsedAndValidated)
{
    const auto tempDir = makeEmptyTempDirectory("scenario-persistence");
    for (const string mode: {"off", "on", "durable"})
    {
        const auto scenarioFile = tempDir / (mode + ".scn");
        ofstream file(scenarioFile);
        file << R"({
  "name": "persistence-test",
  "type": "Point-To-Point",
  "publishers": {
    "id_prefix": "p-",
    "protocol_version": 5,
    "client_count": 1,
    "qos": 1,
    "clean_session": true,
    "topics": "test/topic"
  },
  "subscribers": {
    "id_prefix": "s-",
    "protocol_version": 5,
    "client_count": 1,
    "qos": 1,
    "clean_session": true,
    "topics": "test/topic"
  },
  "server": {
    "hostname": "localhost",
    "port": 1883,
    "username": "user",
    "password": "secret"
  },
  "parameters": {
    "duration_sec": 1,
    "payload_size": 16,
    "publish_rate": 1,
    "persistence": ")" << mode << R"("
  }
})";
        file.close();

        ScenarioEngine engine;
        ASSERT_NO_THROW(engine.load(scenarioFile));
        EXPECT_EQ(string(engine.scenario().m_parameters.m_persistence.asString().c_str()), mode);
    }

    const auto invalidFile = tempDir / "invalid.scn";
    {
        ofstream file(invalidFile);
        file << R"({
  "name": "persistence-test",
  "type": "Point-To-Point",
  "publishers": {
    "id_prefix": "p-",
    "protocol_version": 5,
    "client_count": 1,
    "qos": 1,
    "clean_session": true,
    "topics": "test/topic"
  },
  "subscribers": {
    "id_prefix": "s-",
    "protocol_version": 5,
    "client_count": 1,
    "qos": 1,
    "clean_session": true,
    "topics": "test/topic"
  },
  "server": {
    "hostname": "localhost",
    "port": 1883,
    "username": "user",
    "password": "secret"
  },
  "parameters": {
    "duration_sec": 1,
    "payload_size": 16,
    "publish_rate": 1,
    "persistence": "bogus"
  }
})";
    }
    ScenarioEngine engine;
    EXPECT_THROW(engine.load(invalidFile), Exception);

    filesystem::remove_all(tempDir);
}

TEST(ScenarioUtilityTests, PersistenceDatabaseUriIsParsed)
{
    const auto tempDir = makeEmptyTempDirectory("scenario-persistence-uri");
    const auto scenarioFile = tempDir / "sql-persistent.scn";
    ofstream file(scenarioFile);
    file << R"({
  "name": "persistence-uri-test",
  "type": "Point-To-Point",
  "publishers": {
    "id_prefix": "p-",
    "protocol_version": 5,
    "client_count": 1,
    "qos": 1,
    "clean_session": true,
    "topics": "test/topic"
  },
  "subscribers": {
    "id_prefix": "s-",
    "protocol_version": 5,
    "client_count": 1,
    "qos": 1,
    "clean_session": true,
    "topics": "test/topic"
  },
  "server": {
    "hostname": "localhost",
    "port": 1883,
    "username": "user",
    "password": "secret"
  },
  "parameters": {
    "duration_sec": 1,
    "payload_size": 16,
    "publish_rate": 1,
    "persistence": "on",
    "persistence_database_uri": "postgresql://user:secret@localhost/xmq"
  }
})";
    file.close();

    ScenarioEngine engine;
    ASSERT_NO_THROW(engine.load(scenarioFile));
    EXPECT_EQ(string(engine.scenario().m_parameters.m_persistence_database_uri.asString().c_str()),
              "postgresql://user:secret@localhost/xmq");
    EXPECT_EQ(string(engine.scenario().m_parameters.m_persistence.asString().c_str()), "on");

    filesystem::remove_all(tempDir);
}

TEST(ScenarioUtilityTests, LoadsTwelveNode500KConnections)
{
    // The shipped file references variables; give it the standard values so the test does not
    // depend on the developer's environment or ~/.config/xmq/xmq_runner/xmq_scn.settings. Environment wins
    // over the settings file, so these hold even when one is present.
    EnvironmentVariableGuard prefixGuard("CLIENT_ID_PREFIX");
    EnvironmentVariableGuard protocolGuard("PROTOCOL_VERSION");
    EnvironmentVariableGuard durationGuard("MAX_DURATION_SEC");
    EnvironmentVariableGuard payloadGuard("PAYLOAD_SIZE");
    EnvironmentVariableGuard rateGuard("CONNECTION_RATE");
    setTestEnvironmentVariable("CLIENT_ID_PREFIX", "client-");
    setTestEnvironmentVariable("PROTOCOL_VERSION", "5");
    setTestEnvironmentVariable("MAX_DURATION_SEC", "600");
    setTestEnvironmentVariable("PAYLOAD_SIZE", "16");
    setTestEnvironmentVariable("CONNECTION_RATE", "5000");
    ScenarioEngine engine;
    const auto root = filesystem::path(XMQ_TEST_SCENARIO_DIRECTORY).parent_path().parent_path();
    ASSERT_NO_THROW(engine.load(root / "LoadTest/Cluster-12-500K-Connections.scn"));
    auto& group = engine.scenario().m_publishers;
    EXPECT_EQ(500000, group.m_client_count.asInteger());
    ASSERT_EQ(12U, group.m_servers.size());
    EXPECT_TRUE(group.m_servers.front().m_username.isNull());
    group.m_client_index_start = 1000;
    const CTestClientGroup copy(group);
    EXPECT_EQ(1000, copy.m_client_index_start.asInteger());
    EXPECT_EQ(12U, copy.m_servers.size());
}

TEST(ServerSettingsTests, SettingsFileRespectsXDG_CONFIG_HOME)
{
    const auto tempDir = makeEmptyTempDirectory("xdg-settings");
    EnvironmentVariableGuard xdgGuard("XDG_CONFIG_HOME");
    setTestEnvironmentVariable("XDG_CONFIG_HOME", tempDir.string());

    EXPECT_EQ(ServerSettings::settingsFile(), (tempDir / "xmq" / "xmq_runner" / "xmq_scn.settings"));
    EXPECT_EQ(ServerSettings::userScenarioDirectory(), (tempDir / "xmq" / "xmq_runner"));

    filesystem::remove_all(tempDir);
}

TEST(ServerSettingsTests, LoadMissingFileIsEmptyMap)
{
    const auto tempDir = makeEmptyTempDirectory("load-missing");
    const auto missing = tempDir / "no-such-file.settings";

    EXPECT_TRUE(ServerSettings::load(missing).empty());

    filesystem::remove_all(tempDir);
}

TEST(ServerSettingsTests, LoadReadsProfileOfStrings)
{
    const auto tempDir = makeEmptyTempDirectory("load-object");
    const auto file = tempDir / "xmq_scn.settings";
    {
        ofstream out(file);
        out << R"({"current_profile": "Default", "profiles": [{"name": "Default", "SERVER1": "host:1883", "PAYLOAD_SIZE": "32"}]})";
    }

    const auto settings = ServerSettings::load(file);

    ASSERT_EQ(settings.size(), 2u);
    EXPECT_EQ(settings.at("SERVER1"), "host:1883");
    EXPECT_EQ(settings.at("PAYLOAD_SIZE"), "32");

    filesystem::remove_all(tempDir);
}

TEST(ServerSettingsTests, LoadRejectsNonObjectJson)
{
    const auto tempDir = makeEmptyTempDirectory("load-array");
    const auto file = tempDir / "xmq_scn.settings";
    {
        ofstream out(file);
        out << R"(["not", "an", "object"])";
    }

    EXPECT_THROW(ServerSettings::load(file), sptk::Exception);

    filesystem::remove_all(tempDir);
}

TEST(ServerSettingsTests, LoadRejectsNonStringValue)
{
    const auto tempDir = makeEmptyTempDirectory("load-number");
    const auto file = tempDir / "xmq_scn.settings";
    {
        ofstream out(file);
        out << R"({"current_profile": "Default", "profiles": [{"name": "Default", "PORT": 1883}]})";
    }

    EXPECT_THROW(ServerSettings::load(file), sptk::Exception);

    filesystem::remove_all(tempDir);
}

TEST(ServerSettingsTests, ResolvePrefersEnvironmentThenSettingsThenDefault)
{
    const map<string, string> settings {{"FROM_FILE", "file-value"}};

    // Environment wins over the file - including an empty environment value.
    EnvironmentVariableGuard envGuard("FROM_FILE");
    setTestEnvironmentVariable("FROM_FILE", "env-value");
    EXPECT_EQ(ServerSettings::resolve("FROM_FILE", settings, nullopt).value_or(""), "env-value");
#ifndef _WIN32
    // MSVC's _putenv_s() with an empty string removes the variable; the CRT has no way to set
    // an empty one, so this case is exercised where setenv() can do it.
    setTestEnvironmentVariable("FROM_FILE", "");
    EXPECT_EQ(ServerSettings::resolve("FROM_FILE", settings, nullopt).value_or("fallback"), "");
#endif
    removeTestEnvironmentVariable("FROM_FILE");

    // Without the environment the file value stands.
    EXPECT_EQ(ServerSettings::resolve("FROM_FILE", settings, nullopt).value_or(""), "file-value");

    // Nothing defined: the ${VAR:-default} text, when the scenario gave one.
    EXPECT_FALSE(ServerSettings::resolve("NOT_DEFINED", settings, nullopt).has_value());
    EXPECT_EQ(ServerSettings::resolve("NOT_DEFINED", settings, optional {"fallback"}).value_or(""), "fallback");
}

TEST(ServerSettingsTests, ParseServerUriSplitsUserPasswordHostPort)
{
    const auto server = ServerSettings::parseServerUri("user:Secret#123@thinker10:1883");
    EXPECT_EQ(server.hostname, "thinker10");
    EXPECT_EQ(server.port, 1883);
    EXPECT_EQ(server.username, "user");
    EXPECT_EQ(server.password, "Secret#123");
}

TEST(ServerSettingsTests, ParseServerUriWithoutCredentials)
{
    const auto server = ServerSettings::parseServerUri("localhost:1883");
    EXPECT_EQ(server.hostname, "localhost");
    EXPECT_EQ(server.port, 1883);
    EXPECT_TRUE(server.username.empty());
    EXPECT_TRUE(server.password.empty());
}

TEST(ServerSettingsTests, ParseServerUriThrowsOnGarbage)
{
    EXPECT_THROW(ServerSettings::parseServerUri("no-at-sign"), sptk::Exception);
    EXPECT_THROW(ServerSettings::parseServerUri("user@no-port"), sptk::Exception);
    EXPECT_THROW(ServerSettings::parseServerUri("user@host:notaport"), sptk::Exception);
}

TEST(ServerSettingsTests, ApplySubstitutesEnumeratedPathsAndLeavesTheRestAlone)
{
    const auto tempDir = makeEmptyTempDirectory("apply-enumerated");
    const auto scenarioFile = tempDir / "t.scn";
    {
        ofstream out(scenarioFile);
        out << R"({
  "name": "${NOT_A_PATH}",
  "type": "Point-To-Point",
  "publishers": {
    "id_prefix": "${PUB_PREFIX}",
    "protocol_version": "${PROTOCOL}",
    "client_count": 1,
    "qos": 1,
    "clean_session": true,
    "topics": "${TOPIC_LITERAL}"
  },
  "subscribers": {
    "id_prefix": "subscriber-",
    "protocol_version": 5,
    "client_count": 1,
    "qos": 1,
    "clean_session": true,
    "topics": "test/topic"
  },
  "server": {
    "hostname": "${HOST}",
    "port": "${PORT}",
    "username": "${USER}",
    "password": "${PASS}"
  },
  "parameters": {
    "duration_sec": "${DURATION}",
    "payload_size": 16,
    "publish_rate": 1,
    "persistence_database_uri": "${DB_URI}"
  }
})";
    }

    // A topic field that legitimately contains ${...} is never substituted: "topics" is not in
    // the enumerated substitutable paths, and the name is not either.
    const map<string, string> settings {
        {"TOPIC_LITERAL", "substituted/should/not/happen"},
        {"PUB_PREFIX", "pub-"},
        {"PROTOCOL", "5"},
        {"HOST", "thinker10"},
        {"PORT", "1883"},
        {"USER", "test_user"},
        {"PASS", "test_password"},
        {"DURATION", "60"},
        {"DB_URI", "postgresql://user:pw@localhost:5432"},
    };

    sptk::Buffer buffer;
    buffer.loadFromFile(scenarioFile);
    sptk::xdoc::Document doc;
    doc.load(buffer);
    auto docRoot = doc.root();
    ServerSettings::apply(docRoot, settings, "t.scn");

    const auto& root = doc.root();
    EXPECT_EQ(string(root->findFirst("publishers")->findFirst("id_prefix")->getString()), "pub-");
    EXPECT_EQ(string(root->findFirst("publishers")->findFirst("topics")->getString()), "${TOPIC_LITERAL}");
    EXPECT_EQ(string(root->findFirst("server")->findFirst("hostname")->getString()), "thinker10");
    EXPECT_EQ(root->findFirst("server")->findFirst("port")->getString(), "1883");
    EXPECT_EQ(string(root->findFirst("parameters")->findFirst("duration_sec")->getString()), "60");
    EXPECT_EQ(string(root->findFirst("parameters")->findFirst("persistence_database_uri")->getString()),
              "postgresql://user:pw@localhost:5432");

    filesystem::remove_all(tempDir);
}

TEST(ServerSettingsTests, ApplyThrowsNamingPathVariableAndWhereToSetIt)
{
    const auto tempDir = makeEmptyTempDirectory("apply-undefined");
    const auto scenarioFile = tempDir / "t.scn";
    {
        ofstream out(scenarioFile);
        out << R"({
  "name": "undefined-var",
  "type": "Point-To-Point",
  "publishers": {"id_prefix": "p-", "protocol_version": 5, "client_count": 1, "qos": 1,
                 "clean_session": true, "topics": "test/topic"},
  "subscribers": {"id_prefix": "s-", "protocol_version": 5, "client_count": 1, "qos": 1,
                  "clean_session": true, "topics": "test/topic"},
  "server": {"hostname": "${SERVER1_HOST}", "port": 1883},
  "parameters": {"duration_sec": 1, "payload_size": 16, "publish_rate": 1}
})";
    }

    sptk::Buffer buffer;
    buffer.loadFromFile(scenarioFile);
    sptk::xdoc::Document doc;
    doc.load(buffer);

    try
    {
        auto docRoot = doc.root();
        ServerSettings::apply(docRoot, {}, "t.scn");
        FAIL() << "expected an exception for the undefined ${SERVER1_HOST}";
    }
    catch (const Exception& e)
    {
        const string message = e.message();
        EXPECT_NE(message.find("t.scn"), string::npos) << message;
        EXPECT_NE(message.find("server.hostname"), string::npos) << message;
        EXPECT_NE(message.find("SERVER1_HOST"), string::npos) << message;
        EXPECT_NE(message.find("xmq_scn.settings"), string::npos) << message;
    }

    filesystem::remove_all(tempDir);
}

TEST(ServerSettingsTests, ApplyExpandsWholeServerUriWithFieldOverrides)
{
    const auto tempDir = makeEmptyTempDirectory("apply-uri");
    const auto scenarioFile = tempDir / "t.scn";
    {
        ofstream out(scenarioFile);
        out << R"({
  "name": "whole-server-uri",
  "type": "Point-To-Point",
  "publishers": {"id_prefix": "p-", "protocol_version": 5, "client_count": 1, "qos": 1,
                 "clean_session": true, "topics": "test/topic",
                 "server": "${SERVER1}"},
  "subscribers": {"id_prefix": "s-", "protocol_version": 5, "client_count": 1, "qos": 1,
                  "clean_session": true, "topics": "test/topic"},
  "parameters": {"duration_sec": 1, "payload_size": 16, "publish_rate": 1}
})";
    }

    const map<string, string> settings {
        {"SERVER1", "uri_user:uri_password@uri_host:2222"},
        {"SERVER1_PORT", "9999"},
        {"SERVER1_PASSWORD", "override_password"},
    };

    sptk::Buffer buffer;
    buffer.loadFromFile(scenarioFile);
    sptk::xdoc::Document doc;
    doc.load(buffer);
    auto docRoot = doc.root();
    ServerSettings::apply(docRoot, settings, "t.scn");

    const auto& server = doc.root()->findFirst("publishers")->findFirst("server");
    ASSERT_NE(server, nullptr);
    EXPECT_EQ(server->type(), sptk::xdoc::Node::Type::Object);
    EXPECT_EQ(string(server->findFirst("hostname")->getString()), "uri_host");
    EXPECT_EQ(server->findFirst("port")->getString(), "9999");
    EXPECT_EQ(string(server->findFirst("username")->getString()), "uri_user");
    EXPECT_EQ(string(server->findFirst("password")->getString()), "override_password");

    filesystem::remove_all(tempDir);
}

TEST(ServerSettingsTests, ApplyKeepsNumericFieldsNumeric)
{
    const auto tempDir = makeEmptyTempDirectory("apply-numeric");
    const auto scenarioFile = tempDir / "t.scn";
    {
        ofstream out(scenarioFile);
        out << R"({
  "name": "numeric-fields",
  "type": "Point-To-Point",
  "publishers": {"id_prefix": "p-", "protocol_version": "${PROTOCOL}", "client_count": "${COUNT}",
                 "qos": 1, "clean_session": true, "topics": "test/topic"},
  "subscribers": {"id_prefix": "s-", "protocol_version": 5, "client_count": 1, "qos": 1,
                  "clean_session": true, "topics": "test/topic"},
  "server": {"hostname": "localhost", "port": 1883},
  "parameters": {"duration_sec": 1, "payload_size": 16, "publish_rate": 1}
})";
    }

    const map<string, string> settings {
        {"PROTOCOL", "5"},
        {"COUNT", "4"},
    };

    sptk::Buffer buffer;
    buffer.loadFromFile(scenarioFile);
    sptk::xdoc::Document doc;
    doc.load(buffer);
    auto docRoot = doc.root();
    ServerSettings::apply(docRoot, settings, "t.scn");

    const auto& group = doc.root()->findFirst("publishers");
    EXPECT_EQ(group->findFirst("protocol_version")->type(), sptk::xdoc::Node::Type::Number);
    EXPECT_EQ(group->findFirst("client_count")->type(), sptk::xdoc::Node::Type::Number);
    EXPECT_EQ(group->findFirst("protocol_version")->getString(), "5");
    EXPECT_EQ(group->findFirst("client_count")->getString(), "4");

    filesystem::remove_all(tempDir);
}

TEST(ServerSettingsTests, ApplyUsesScenarioDefaultWhenNothingElseDefines)
{
    const auto tempDir = makeEmptyTempDirectory("apply-default");
    const auto scenarioFile = tempDir / "t.scn";
    {
        ofstream out(scenarioFile);
        out << R"({
  "name": "scenario-default",
  "type": "Point-To-Point",
  "publishers": {"id_prefix": "p-", "protocol_version": 5, "client_count": 1, "qos": 1,
                 "clean_session": true, "topics": "test/topic"},
  "subscribers": {"id_prefix": "s-", "protocol_version": 5, "client_count": 1, "qos": 1,
                  "clean_session": true, "topics": "test/topic"},
  "server": {"hostname": "${HOST:-localhost}", "port": "${PORT:-1883}"},
  "parameters": {"duration_sec": 1, "payload_size": 16, "publish_rate": 1}
})";
    }

    sptk::Buffer buffer;
    buffer.loadFromFile(scenarioFile);
    sptk::xdoc::Document doc;
    doc.load(buffer);
    auto docRoot = doc.root();
    ServerSettings::apply(docRoot, {}, "t.scn");

    const auto& server = doc.root()->findFirst("server");
    EXPECT_EQ(string(server->findFirst("hostname")->getString()), "localhost");
    EXPECT_EQ(server->findFirst("port")->getString(), "1883");

    filesystem::remove_all(tempDir);
}


TEST(ServerSettingsTests, UndefinedVariableInPublisherServerNamesFullPath)
{
    const auto tempDir = makeEmptyTempDirectory("apply-publisher-path");
    const auto scenarioFile = tempDir / "t.scn";
    {
        ofstream out(scenarioFile);
        out << R"({
  "name": "nested-server",
  "type": "Point-To-Point",
  "publishers": {"id_prefix": "p-", "protocol_version": 5, "client_count": 1, "qos": 1,
                 "clean_session": true, "topics": "t",
                 "server": {"hostname": "${SERVER1_HOST}", "port": 1883}},
  "parameters": {"duration_sec": 1, "message_count": 1, "payload_size": 16}
})";
    }

    EnvironmentVariableGuard hostGuard("SERVER1_HOST");
    removeTestEnvironmentVariable("SERVER1_HOST");
    sptk::Buffer buffer;
    buffer.loadFromFile(scenarioFile);
    sptk::xdoc::Document doc;
    doc.load(buffer);
    auto docRoot = doc.root();
    try
    {
        ServerSettings::apply(docRoot, {}, "t.scn");
        FAIL() << "expected an exception for undefined SERVER1_HOST";
    }
    catch (const sptk::Exception& e)
    {
        EXPECT_NE(e.message().find("publishers.server.hostname"), string::npos) << e.message();
        EXPECT_EQ(e.message().find("': server.hostname"), string::npos) << e.message();
    }

    filesystem::remove_all(tempDir);
}

TEST(ServerSettingsTests, NumericOverflowAndBadPortThrowSptkException)
{
    const auto tempDir = makeEmptyTempDirectory("apply-overflow");
    const auto scenarioFile = tempDir / "t.scn";
    {
        ofstream out(scenarioFile);
        out << R"({
  "name": "overflow-port",
  "type": "Point-To-Point",
  "publishers": {"id_prefix": "p-", "protocol_version": 5, "client_count": 1, "qos": 1,
                 "clean_session": true, "topics": "t",
                 "server": {"hostname": "localhost", "port": "${PORT_X}"}},
  "parameters": {"duration_sec": 1, "message_count": 1, "payload_size": 16}
})";
    }

    for (const char* bad: {"99999999999999999999999", "4294971879", "-1", "0", "70000", "abc"})
    {
        sptk::Buffer buffer;
        buffer.loadFromFile(scenarioFile);
        sptk::xdoc::Document doc;
        doc.load(buffer);
        auto docRoot = doc.root();
        EXPECT_THROW(ServerSettings::apply(docRoot, {{"PORT_X", bad}}, "t.scn"), sptk::Exception) << bad;
    }

    filesystem::remove_all(tempDir);
}

TEST(ServerSettingsTests, BadServerUriErrorNamesSettingsFileAndVariable)
{
    EnvironmentVariableGuard serverGuard("SERVER1");
    removeTestEnvironmentVariable("SERVER1");
    const map<string, string> settings {{"SERVER1", "user@host"}};
    try
    {
        ServerSettings::expandServerUri("${SERVER1}", settings, "t.scn", "publishers.server");
        FAIL() << "expected an exception for malformed URI user@host";
    }
    catch (const sptk::Exception& e)
    {
        const auto message = e.message();
        EXPECT_NE(message.find("SERVER1: cannot parse \"user@host\""), string::npos) << message;
        EXPECT_NE(message.find(ServerSettings::settingsFile().string()), string::npos) << message;
    }
}

TEST(ServerSettingsTests, LoadTreatsEmptyAndWhitespaceFilesAsEmptyMap)
{
    const auto tempDir = makeEmptyTempDirectory("load-empty");
    const auto empty = tempDir / "empty.settings";
    {
        ofstream out(empty);
    }
    EXPECT_TRUE(ServerSettings::load(empty).empty());

    const auto whitespace = tempDir / "whitespace.settings";
    {
        ofstream out(whitespace);
        out << " \n\t\r\n";
    }
    EXPECT_TRUE(ServerSettings::load(whitespace).empty());

    filesystem::remove_all(tempDir);
}

TEST(ServerSettingsTests, LoadMalformedJsonMessageNamesFileWithoutSourceSuffix)
{
    const auto tempDir = makeEmptyTempDirectory("load-malformed");
    const auto file = tempDir / "xmq_scn.settings";
    {
        ofstream out(file);
        out << "{";
    }
    try
    {
        (void) ServerSettings::load(file);
        FAIL() << "expected an exception for malformed JSON";
    }
    catch (const sptk::Exception& e)
    {
        const auto message = e.message();
        EXPECT_NE(message.find(file.string()), string::npos) << message;
        EXPECT_EQ(message.find("Document.cpp"), string::npos) << message;
        EXPECT_EQ(message.find('\0'), string::npos);
        EXPECT_EQ(message.find('\n'), string::npos);
    }

    filesystem::remove_all(tempDir);
}

TEST(ServerSettingsTests, ApplySubstitutesOneCharacterVariable)
{
    EnvironmentVariableGuard aGuard("A");
    removeTestEnvironmentVariable("A");
    const auto tempDir = makeEmptyTempDirectory("apply-one-char");
    const auto scenarioFile = tempDir / "t.scn";
    {
        ofstream out(scenarioFile);
        out << R"({
  "name": "one-char",
  "type": "Point-To-Point",
  "publishers": {"id_prefix": "p-", "protocol_version": 5, "client_count": 1, "qos": 1,
                 "clean_session": true, "topics": "t"},
  "subscribers": {"id_prefix": "s-", "protocol_version": 5, "client_count": 1, "qos": 1,
                  "clean_session": true, "topics": "t"},
  "server": {"hostname": "${A}", "port": 1883, "username": "user", "password": "secret"},
  "parameters": {"duration_sec": 1, "payload_size": 16, "publish_rate": 1}
})";
    }

    sptk::Buffer buffer;
    buffer.loadFromFile(scenarioFile);
    sptk::xdoc::Document doc;
    doc.load(buffer);
    auto docRoot = doc.root();
    ServerSettings::apply(docRoot, {{"A", "broker.test"}}, "t.scn");

    EXPECT_EQ(string(doc.root()->findFirst("server")->findFirst("hostname")->getString()), "broker.test");

    filesystem::remove_all(tempDir);
}

TEST(ServerSettingsTests, ApplyHonoursEmptyDefault)
{
    EnvironmentVariableGuard prefixGuard("MAP_PREFIX");
    removeTestEnvironmentVariable("MAP_PREFIX");
    const auto tempDir = makeEmptyTempDirectory("apply-empty-default");
    const auto scenarioFile = tempDir / "t.scn";
    {
        ofstream out(scenarioFile);
        out << R"({
  "name": "empty-default",
  "type": "Point-To-Point",
  "publishers": {"id_prefix": "${MAP_PREFIX:-}", "protocol_version": 5, "client_count": 1, "qos": 1,
                 "clean_session": true, "topics": "t"},
  "subscribers": {"id_prefix": "s-", "protocol_version": 5, "client_count": 1, "qos": 1,
                  "clean_session": true, "topics": "t"},
  "server": {"hostname": "localhost", "port": 1883, "username": "user", "password": "secret"},
  "parameters": {"duration_sec": 1, "payload_size": 16, "publish_rate": 1}
})";
    }

    sptk::Buffer buffer;
    buffer.loadFromFile(scenarioFile);
    sptk::xdoc::Document doc;
    doc.load(buffer);
    auto docRoot = doc.root();
    ASSERT_NO_THROW(ServerSettings::apply(docRoot, {}, "t.scn"));

    EXPECT_EQ(string(doc.root()->findFirst("publishers")->findFirst("id_prefix")->getString()), "");

    filesystem::remove_all(tempDir);
}

TEST(ServerSettingsTests, ExpandServerUriAlwaysHasAllFourHostFields)
{
    EnvironmentVariableGuard serverGuard("SERVER1");
    removeTestEnvironmentVariable("SERVER1");

    for (const string uri: {"localhost:1883", "user@localhost:1883", "user:@localhost:1883"})
    {
        const auto node = ServerSettings::expandServerUri("${SERVER1}", {{"SERVER1", uri}}, "t.scn", "server");
        ASSERT_NE(node, nullptr) << uri;
        EXPECT_NE(node->findFirst("hostname"), nullptr) << uri;
        EXPECT_NE(node->findFirst("port"), nullptr) << uri;
        const auto username = node->findFirst("username");
        const auto password = node->findFirst("password");
        ASSERT_NE(username, nullptr) << uri;
        ASSERT_NE(password, nullptr) << uri;
        EXPECT_EQ(string(password->getString()), "") << uri;
    }
}

TEST(ScenarioUtilityTests, ResolveScenarioFileFindsFileInUserScenarioDirectory)
{
    const auto tempDir = makeEmptyTempDirectory("user-scenario-dir");
    const auto executableDirectory = tempDir / "bin";
    filesystem::create_directories(executableDirectory);
    const auto emptyCwd = makeEmptyTempDirectory("user-scenario-cwd");
    EnvironmentVariableGuard xdgGuard("XDG_CONFIG_HOME");
    setTestEnvironmentVariable("XDG_CONFIG_HOME", tempDir.string());

    const auto userDirectory = tempDir / "xmq" / "xmq_runner";
    writeFile(userDirectory / "My" / "custom.scn");

    {
        const CurrentDirectoryGuard guard(emptyCwd);

        const auto resolved = Scenario::resolveScenarioFile("My/custom.scn", executableDirectory);

        EXPECT_TRUE(filesystem::exists(resolved));
        EXPECT_TRUE(filesystem::equivalent(resolved, userDirectory / "My" / "custom.scn"));
    }

    filesystem::remove_all(tempDir);
    filesystem::remove_all(emptyCwd);
}

TEST(ScenarioUtilityTests, ListScenariosAddsUserGroup)
{
    const auto tempDir = makeEmptyTempDirectory("list-user-group");
    const auto executableDirectory = tempDir / "bin";
    filesystem::create_directories(executableDirectory);
    const auto emptyCwd = makeEmptyTempDirectory("list-user-group-cwd");
    EnvironmentVariableGuard xdgGuard("XDG_CONFIG_HOME");
    setTestEnvironmentVariable("XDG_CONFIG_HOME", tempDir.string());

    const auto userDirectory = tempDir / "xmq" / "xmq_runner";
    writeFile(userDirectory / "zeta.scn");
    writeFile(userDirectory / "alpha.scn");
    writeFile(tempDir / "share" / "xmq" / "Basic" / "Fan-Out.scn");

    {
        const CurrentDirectoryGuard guard(emptyCwd);

        const auto groups = Scenario::listScenarios(executableDirectory);

        ASSERT_EQ(groups.size(), 2u);
        const auto user = groups.find("user");
        ASSERT_NE(user, groups.end());
        EXPECT_EQ(user->second, (vector<string> {"alpha.scn", "zeta.scn"}));
        EXPECT_NE(groups.find("Basic"), groups.end());
    }

    filesystem::remove_all(tempDir);
    filesystem::remove_all(emptyCwd);
}

TEST(ServerSettingsTests, LoadProfilesReadsNewFormatAndResolvesCurrent)
{
    const auto tempDir = makeEmptyTempDirectory("profiles-new");
    const auto file = tempDir / "xmq_scn.settings";
    {
        ofstream out(file);
        out << R"({"current_profile": "Second", "profiles": [{"name": "Default", "HOST": "d"}, {"name": "Second", "HOST": "s", "PORT": "1883"}]})";
    }

    const auto data = ServerSettings::loadProfiles(file);

    ASSERT_EQ(data.currentProfile, "Second");
    ASSERT_EQ(data.profiles.size(), 2u);
    const auto* current = data.current();
    ASSERT_NE(current, nullptr);
    EXPECT_EQ(current->name, "Second");
    EXPECT_EQ(current->values.at("HOST"), "s");
    EXPECT_EQ(current->values.at("PORT"), "1883");
    EXPECT_EQ(ServerSettings::load(file).at("PORT"), "1883");

    filesystem::remove_all(tempDir);
}

TEST(ServerSettingsTests, LoadSelectsNamedProfile)
{
    const auto tempDir = makeEmptyTempDirectory("load-named-profile");
    const auto file = tempDir / "xmq_scn.settings";
    {
        ofstream out(file);
        out << R"({"current_profile": "Default", "profiles": [{"name": "Default", "HOST": "d"}, {"name": "Windows", "HOST": "win", "PORT": "1883"}]})";
    }

    const auto settings = ServerSettings::load(file, "Windows");

    EXPECT_EQ(settings.at("HOST"), "win");
    EXPECT_EQ(settings.at("PORT"), "1883");
    EXPECT_EQ(ServerSettings::load(file).at("HOST"), "d");

    filesystem::remove_all(tempDir);
}

TEST(ServerSettingsTests, LoadUsesProfileEnvironmentVariable)
{
    EnvironmentVariableGuard guard("XMQ_SCN_PROFILE");
    const auto tempDir = makeEmptyTempDirectory("load-env-profile");
    const auto file = tempDir / "xmq_scn.settings";
    {
        ofstream out(file);
        out << R"({"current_profile": "Default", "profiles": [{"name": "Default", "HOST": "d"}, {"name": "Windows", "HOST": "win"}]})";
    }

    setTestEnvironmentVariable("XMQ_SCN_PROFILE", "Windows");
    EXPECT_EQ(ServerSettings::load(file).at("HOST"), "win");
    EXPECT_EQ(ServerSettings::load(file, "Default").at("HOST"), "d");

    filesystem::remove_all(tempDir);
}

TEST(ServerSettingsTests, UnknownProfileErrorNamesFileAndProfile)
{
    const auto tempDir = makeEmptyTempDirectory("load-unknown-profile");
    const auto file = tempDir / "xmq_scn.settings";
    {
        ofstream out(file);
        out << R"({"current_profile": "Default", "profiles": [{"name": "Default", "HOST": "d"}]})";
    }

    try
    {
        (void) ServerSettings::load(file, "MissingProfile");
        FAIL() << "expected an unknown profile to be rejected";
    }
    catch (const sptk::Exception& e)
    {
        const auto message = e.message();
        EXPECT_NE(message.find(file.string()), string::npos) << message;
        EXPECT_NE(message.find("MissingProfile"), string::npos) << message;
    }

    filesystem::remove_all(tempDir);
}

TEST(ServerSettingsTests, LoadProfilesRejectsFlatFormat)
{
    const auto tempDir = makeEmptyTempDirectory("profiles-flat");
    const auto file = tempDir / "xmq_scn.settings";
    {
        ofstream out(file);
        out << R"({"HOST": "flat", "PORT": "1883"})";
    }

    try
    {
        (void) ServerSettings::loadProfiles(file);
        FAIL() << "expected the old flat settings format to be rejected";
    }
    catch (const sptk::Exception& e)
    {
        const auto message = e.message();
        EXPECT_NE(message.find(file.string()), string::npos) << message;
        EXPECT_NE(message.find("profiles"), string::npos) << message;
    }

    filesystem::remove_all(tempDir);
}

TEST(ServerSettingsTests, LoadProfilesRejectsDuplicateNames)
{
    const auto tempDir = makeEmptyTempDirectory("profiles-dup");
    const auto file = tempDir / "xmq_scn.settings";
    {
        ofstream out(file);
        out << R"({"current_profile": "Default", "profiles": [{"name": "Default"}, {"name": "Default"}]})";
    }

    EXPECT_THROW((void)ServerSettings::loadProfiles(file), sptk::Exception);

    filesystem::remove_all(tempDir);
}

TEST(ServerSettingsTests, LoadProfilesRejectsMissingDefaultProfile)
{
    const auto tempDir = makeEmptyTempDirectory("profiles-no-default");
    const auto file = tempDir / "xmq_scn.settings";
    {
        ofstream out(file);
        out << R"({"current_profile": "Other", "profiles": [{"name": "Other"}]})";
    }

    EXPECT_THROW((void)ServerSettings::loadProfiles(file), sptk::Exception);

    filesystem::remove_all(tempDir);
}

TEST(ServerSettingsTests, LoadProfilesFallsBackToDefaultWhenCurrentIsMissing)
{
    const auto tempDir = makeEmptyTempDirectory("profiles-missing-current");
    const auto file = tempDir / "xmq_scn.settings";
    {
        ofstream out(file);
        out << R"({"current_profile": "Gone", "profiles": [{"name": "Default", "HOST": "d"}, {"name": "Other"}]})";
    }

    const auto data = ServerSettings::loadProfiles(file);

    EXPECT_EQ(data.currentProfile, "Default");
    EXPECT_EQ(ServerSettings::load(file).at("HOST"), "d");

    filesystem::remove_all(tempDir);
}

TEST(ServerSettingsTests, WriteProfilesRoundTripsAndHasMode600)
{
    const auto tempDir = makeEmptyTempDirectory("profiles-roundtrip");
    const auto file = tempDir / "xmq_scn.settings";

    xmq::scn::SettingsFile data;
    data.currentProfile = "Second";
    xmq::scn::Profile defaultProfile {"Default", {{"HOST", "d"}}};
    xmq::scn::Profile second {"Second", {{"HOST", "s"}, {"PORT", "1883"}}};
    data.profiles.push_back(defaultProfile);
    data.profiles.push_back(second);

    ServerSettings::writeProfiles(file, data);

    const auto reread = ServerSettings::loadProfiles(file);
    EXPECT_EQ(reread.currentProfile, "Second");
    ASSERT_EQ(reread.profiles.size(), 2u);
    EXPECT_EQ(reread.profiles[1].values.at("PORT"), "1883");

#ifndef _WIN32
    // Windows has no owner/group/other bits; std::filesystem::status() reports everything permitted.
    const auto mode = filesystem::status(file).permissions();
    EXPECT_EQ(static_cast<int>(mode), 0600); // 600: only the owner may read or write
#endif

    filesystem::remove_all(tempDir);
}

TEST(ServerSettingsTests, WriteProfilesRefusesWithoutDefault)
{
    const auto tempDir = makeEmptyTempDirectory("profiles-refuses");
    const auto file = tempDir / "xmq_scn.settings";

    xmq::scn::SettingsFile data;
    data.currentProfile = "Other";
    data.profiles.push_back({"Other", {{"HOST", "x"}}});

    EXPECT_THROW(ServerSettings::writeProfiles(file, data), sptk::Exception);

    filesystem::remove_all(tempDir);
}
