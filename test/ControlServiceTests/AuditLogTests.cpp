/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "ControlServiceTests.h"
#include "common/DirectoryNames.h"
#include "server/AuditLog.h"

#include <sptk5/Base64.h>

#include <gtest/gtest.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <ranges>
#include <sstream>

using namespace std;
using namespace sptk;
using namespace xmq;

namespace {

filesystem::path testDirectory(const string& label)
{
    static atomic<unsigned long long> counter {0};
    const auto stamp = chrono::steady_clock::now().time_since_epoch().count();
    const auto directory = filesystem::temp_directory_path() /
                           ("xmq_audit_" + label + "_" + to_string(stamp) + "_" + to_string(++counter));
    error_code ignored;
    filesystem::remove_all(directory, ignored);
    filesystem::create_directories(directory);
    return directory;
}

string readText(const filesystem::path& path)
{
    ifstream input(path, ios::binary);
    stringstream text;
    text << input.rdbuf();
    return text.str();
}

vector<string> readLines(const filesystem::path& path)
{
    ifstream input(path);
    vector<string> lines;
    string line;
    while (getline(input, line))
    {
        if (!line.empty())
        {
            lines.push_back(line);
        }
    }
    return lines;
}

string jsonEscapeValue(const string& value)
{
    string escaped;
    for (const auto character: value)
    {
        switch (character)
        {
            case '\"': escaped += "\\\""; break;
            case '\\': escaped += "\\\\"; break;
            case '\n': escaped += "\\n"; break;
            case '\r': escaped += "\\r"; break;
            case '\t': escaped += "\\t"; break;
            default: escaped += character; break;
        }
    }
    return escaped;
}

bool hasField(const string& line, const string& name, const string& value)
{
    return line.find("\"" + name + "\":\"" + jsonEscapeValue(value) + "\"") != string::npos;
}

string joinLines(const vector<string>& lines)
{
    string joined;
    for (const auto& line: lines)
    {
        joined += line;
        joined += '\n';
    }
    return joined;
}

/// Events written after the current end of the file, for a test that runs operations in sequence.
vector<string> newLines(const filesystem::path& path, const size_t start)
{
    const auto lines = readLines(path);
    if (lines.size() <= start)
    {
        return {};
    }
    return {lines.begin() + static_cast<ptrdiff_t>(start), lines.end()};
}

} // namespace

TEST(AuditLogTests, writesJsonRecordsAppendsAcrossRestartAndRotatesByDay)
{
    const auto directory = testDirectory("unit");
    const auto path = directory / "audit.log";
    string now = "2026-12-24T10:00:00.000+11:00";

    AuditLog first([&now] { return now; });
    first.write(path, 0, "admin", "user.add", "alice", true, "", "node-one", "localhost:8883", "control-api",
                "203.0.113.7");
    first.write(path, 0, "ad\"min", "user.modify", "ali\nce", false, "bad \"quote\" \\ newline\n", "node-one",
                "localhost:8883", "control-api", "198.51.100.4");
    first.close();

    auto lines = readLines(path);
    ASSERT_EQ(2U, lines.size());
    EXPECT_TRUE(hasField(lines[0], "operation", "user.add"));
    EXPECT_TRUE(hasField(lines[0], "target", "alice"));
    EXPECT_TRUE(hasField(lines[0], "user", "admin"));
    EXPECT_TRUE(hasField(lines[0], "result", "success"));
    EXPECT_TRUE(hasField(lines[0], "node", "node-one"));
    EXPECT_TRUE(hasField(lines[0], "node_address", "localhost:8883"));
    EXPECT_TRUE(hasField(lines[0], "source", "control-api"));
    EXPECT_TRUE(hasField(lines[0], "source_address", "203.0.113.7"));
    EXPECT_NE(lines[0].find("\"timestamp\":\"2026-12-24T10:00:00.000+11:00\""), string::npos);
    EXPECT_TRUE(hasField(lines[1], "source_address", "198.51.100.4"));
    EXPECT_NE(lines[1].find("\"user\":\"ad\\\"min\""), string::npos);
    EXPECT_NE(lines[1].find("\"target\":\"ali\\nce\""), string::npos);
    EXPECT_NE(lines[1].find("\"detail\":\"bad \\\"quote\\\" \\\\ newline\\n\""), string::npos);
    EXPECT_TRUE(hasField(lines[1], "result", "failure"));

#ifndef _WIN32
    const auto permissions = filesystem::status(path).permissions();
    EXPECT_TRUE((permissions & filesystem::perms::owner_read) != filesystem::perms::none);
    EXPECT_TRUE((permissions & filesystem::perms::owner_write) != filesystem::perms::none);
    EXPECT_TRUE((permissions & filesystem::perms::group_read) == filesystem::perms::none);
    EXPECT_TRUE((permissions & filesystem::perms::others_read) == filesystem::perms::none);
#endif

    // A new process, same day: the file is appended to, not replaced.
    {
        AuditLog second([&now] { return now; });
        second.write(path, 0, "admin", "server.stop", "this node", true, "", "node-one",
                     "localhost:8883", "control-api", "203.0.113.7");
    }
    EXPECT_EQ(3U, readLines(path).size());

    // The next calendar day: the active file becomes a dated archive and a fresh active file
    // receives the new record.
    now = "2026-12-25T09:00:00.000+11:00";
    {
        AuditLog third([&now] { return now; });
        third.write(path, 0, "admin", "server.start", "this node", true, "", "node-one",
                    "localhost:8883", "control-api", "203.0.113.7");
    }
    lines = readLines(path);
    ASSERT_EQ(1U, lines.size());
    EXPECT_TRUE(hasField(lines[0], "operation", "server.start"));

    size_t archives = 0;
    filesystem::path archive;
    for (const auto& entry: filesystem::directory_iterator(directory))
    {
        if (entry.path().filename().string().starts_with("audit.log."))
        {
            ++archives;
            archive = entry.path();
        }
    }
    EXPECT_EQ(1U, archives);
    const auto archivedLines = readLines(archive);
    ASSERT_EQ(3U, archivedLines.size());
    EXPECT_TRUE(hasField(archivedLines.front(), "operation", "user.add"));
    EXPECT_TRUE(hasField(archivedLines.back(), "operation", "server.stop"));

    error_code ignored;
    filesystem::remove_all(directory, ignored);
}

TEST(AuditLogTests, rotatesAnExistingFileFromAnEarlierDay)
{
    const auto directory = testDirectory("restart");
    const auto path = directory / "audit.log";
    {
        ofstream previous(path);
        previous << R"({"timestamp":"2026-12-24T23:59:59.999+11:00","operation":"login","result":"success"})" << '\n';
    }

    string now = "2026-12-25T09:00:00.000+11:00";
    AuditLog log([&now] { return now; });
    log.write(path, 0, "admin", "server.start", "this node", true, "", "node", "localhost:8883", "control-api",
              "203.0.113.7");

    const auto lines = readLines(path);
    ASSERT_EQ(1U, lines.size());
    EXPECT_TRUE(hasField(lines[0], "operation", "server.start"));

    bool archived = false;
    for (const auto& entry: filesystem::directory_iterator(directory))
    {
        if (entry.path().filename().string().starts_with("audit.log."))
        {
            archived = true;
            EXPECT_NE(readText(entry.path()).find("\"operation\":\"login\""), string::npos);
        }
    }
    EXPECT_TRUE(archived);

    error_code ignored;
    filesystem::remove_all(directory, ignored);
}

TEST(AuditLogTests, keepsOnlyTheConfiguredNumberOfDailyArchives)
{
    const auto directory = testDirectory("keep");
    const auto path = directory / "audit.log";
    string now = "2026-12-24T09:00:00.000+11:00";
    AuditLog log([&now] { return now; });
    log.write(path, 1, "admin", "user.add", "one", true, "", "node", "localhost:8883", "control-api", "203.0.113.7");
    now = "2026-12-25T09:00:00.000+11:00";
    log.write(path, 1, "admin", "user.add", "two", true, "", "node", "localhost:8883", "control-api", "203.0.113.7");
    now = "2026-12-26T09:00:00.000+11:00";
    log.write(path, 1, "admin", "user.add", "three", true, "", "node", "localhost:8883", "control-api", "203.0.113.7");

    size_t archives = 0;
    for (const auto& entry: filesystem::directory_iterator(directory))
    {
        if (entry.path().filename().string().starts_with("audit.log."))
        {
            ++archives;
        }
    }
    EXPECT_EQ(1U, archives);

    error_code ignored;
    filesystem::remove_all(directory, ignored);
}

TEST(AuditLogTests, refusesDestinationsItCannotWrite)
{
    const auto directory = testDirectory("invalid");
    const auto path = directory / "audit.log";

    AuditLog log;
    EXPECT_THROW(log.prepare(directory, 0), Exception);

    const auto blocker = directory / "blocker";
    {
        ofstream file(blocker);
        file << "not a directory";
    }
    try
    {
        log.prepare(blocker / "audit.log", 0);
        FAIL() << "a path below a regular file was accepted";
    }
    catch (const Exception& error)
    {
        EXPECT_NE(string(error.message().c_str()).find("blocker"), string::npos);
    }

    EXPECT_THROW(log.prepare(path, -1), Exception);

    error_code ignored;
    filesystem::remove_all(directory, ignored);
}

// ---------------------------------------------------------------------------------------------------------------------

/**
 * @brief Audit events written through ControlService on a test broker.
 */
class XMQ_AuditLogTests : public XMQ_ControlServiceTests
{
protected:
    CAudit            m_savedAudit;
    filesystem::path  m_directory;
    filesystem::path  m_auditPath;

    void SetUp() override
    {
        XMQ_ControlServiceTests::SetUp();
        const auto settings = server()->getSettings();
        m_savedAudit = settings->m_audit;
        m_directory = testDirectory("integration");
        m_auditPath = m_directory / "audit.log";
        settings->m_audit.m_enabled = true;
        settings->m_audit.m_path = m_auditPath.string().c_str();
        settings->m_audit.m_keep_days = 0;
    }

    void TearDown() override
    {
        const auto settings = server()->getSettings();
        settings->m_audit = m_savedAudit;
        error_code ignored;
        filesystem::remove_all(m_directory, ignored);
        XMQ_ControlServiceTests::TearDown();
    }

    HttpAuthentication signIn(const std::string& remoteAddress = {})
    {
        const auto token = Login("admin", "admin");
        return HttpAuthentication("bearer " + token, remoteAddress.c_str());
    }
};

TEST_F(XMQ_AuditLogTests, loginRecordsSuccessAndFailure)
{
    CLogin failed;
    failed.m_username = "admin";
    failed.m_password = "wrong-password";
    CLoginResponse failedResponse;
    HttpAuthentication failedAuthentication("", "203.0.113.9");
    try
    {
        m_controlService->Login(failed, failedResponse, &failedAuthentication);
        FAIL() << "a refused sign-in answered with a session";
    }
    catch (const sptk::HTTPException& e)
    {
        EXPECT_EQ(401U, e.statusCode()) << e.what();
        EXPECT_NE(string::npos, string(e.what()).find("Invalid username or password")) << e.what();
    }

    CLogin success;
    success.m_username = "admin";
    success.m_password = "admin";
    CLoginResponse successResponse;
    HttpAuthentication successAuthentication("", "203.0.113.10");
    m_controlService->Login(success, successResponse, &successAuthentication);
    ASSERT_TRUE(successResponse.m_result.m_success.asBool()) << successResponse.m_result.m_description.asString();
    EXPECT_FALSE(successResponse.m_token.asString().empty());

    const auto lines = readLines(m_auditPath);
    ASSERT_EQ(2U, lines.size());
    EXPECT_TRUE(hasField(lines[0], "operation", "login"));
    EXPECT_TRUE(hasField(lines[0], "target", "admin"));
    EXPECT_TRUE(hasField(lines[0], "user", "admin"));
    EXPECT_TRUE(hasField(lines[0], "source", "control-api"));
    EXPECT_TRUE(hasField(lines[0], "source_address", "203.0.113.9"));
    EXPECT_TRUE(hasField(lines[0], "result", "failure"));
    EXPECT_NE(lines[0].find("Invalid username or password"), string::npos);

    EXPECT_TRUE(hasField(lines[1], "operation", "login"));
    EXPECT_TRUE(hasField(lines[1], "result", "success"));
    EXPECT_TRUE(hasField(lines[1], "node", "primary"));
    EXPECT_TRUE(hasField(lines[1], "source", "control-api"));
    EXPECT_TRUE(hasField(lines[1], "source_address", "203.0.113.10"));
}

TEST_F(XMQ_AuditLogTests, administrativeActionsAreRecorded)
{
    auto authentication = signIn("198.51.100.10");
    const size_t start = readLines(m_auditPath).size();

    // Accounts.
    const string suffix = to_string(chrono::steady_clock::now().time_since_epoch().count());
    const string userName = "audit-user-" + suffix;
    CUser user;
    user.m_id = 10;
    user.m_username = userName.c_str();
    user.m_password = "Password-1!";
    user.m_is_enabled = true;

    CUserControl userRequest;
    CUserControlResponse userResponse;
    userRequest.m_action = "add";
    userRequest.m_user = user;
    m_controlService->UserControl(userRequest, userResponse, &authentication);
    ASSERT_TRUE(userResponse.m_result.m_success.asBool()) << userResponse.m_result.m_description.asString();

    user.m_id = server()->getSettings()->userManager().findUser(userName).m_id;
    userRequest.m_action = "modify";
    userRequest.m_user = user;
    userRequest.m_user.m_password = "Password-2!";
    m_controlService->UserControl(userRequest, userResponse, &authentication);
    ASSERT_TRUE(userResponse.m_result.m_success.asBool()) << userResponse.m_result.m_description.asString();

    userRequest.m_action = "remove";
    userRequest.m_user = user;
    m_controlService->UserControl(userRequest, userResponse, &authentication);
    ASSERT_TRUE(userResponse.m_result.m_success.asBool()) << userResponse.m_result.m_description.asString();

    // Groups and topic permissions.
    const string groupName = "audit_group_" + suffix;
    CUserGroupControl groupRequest;
    CUserGroupControlResponse groupResponse;
    groupRequest.m_action = "add";
    groupRequest.m_group.m_name = groupName.c_str();
    m_controlService->UserGroupControl(groupRequest, groupResponse, &authentication);
    ASSERT_TRUE(groupResponse.m_result.m_success.asBool()) << groupResponse.m_result.m_description.asString();

    CPermissionsControl permissionRequest;
    CPermissionsControlResponse permissionResponse;
    permissionRequest.m_action = "add";
    permissionRequest.m_rule.m_group = groupName.c_str();
    permissionRequest.m_rule.m_action = "subscribe";
    permissionRequest.m_rule.m_deny = false;
    permissionRequest.m_rule.m_filter = "audit/#";
    m_controlService->PermissionsControl(permissionRequest, permissionResponse, &authentication);
    ASSERT_TRUE(permissionResponse.m_result.m_success.asBool())
        << permissionResponse.m_result.m_description.asString();

    int ruleId = 0;
    for (const auto& rule: permissionResponse.m_rules)
    {
        if (rule.m_group.asString() == groupName && rule.m_filter.asString() == "audit/#")
        {
            ruleId = static_cast<int>(rule.m_id.asInteger());
        }
    }
    ASSERT_NE(0, ruleId);
    CPermissionsControl removePermission;
    CPermissionsControlResponse removedPermission;
    removePermission.m_action = "remove";
    removePermission.m_rule_id = ruleId;
    m_controlService->PermissionsControl(removePermission, removedPermission, &authentication);
    ASSERT_TRUE(removedPermission.m_result.m_success.asBool())
        << removedPermission.m_result.m_description.asString();

    groupRequest.m_action = "remove";
    m_controlService->UserGroupControl(groupRequest, groupResponse, &authentication);
    ASSERT_TRUE(groupResponse.m_result.m_success.asBool()) << groupResponse.m_result.m_description.asString();

    // A listener change: add and remove a temporary listener on a free port.
    // Below the ephemeral range floor, as the other listener tests do.
    constexpr uint16_t listenerPort = 9893;
    CListenerControl listenerRequest;
    CListenerControlResponse listenerResponse;
    listenerRequest.m_action = "add";
    listenerRequest.m_listener.m_name = "audit-listener";
    listenerRequest.m_listener.m_protocol = "MQTT";
    listenerRequest.m_listener.m_bind_ip = "127.0.0.1";
    listenerRequest.m_listener.m_port = listenerPort;
    listenerRequest.m_listener.m_threads = 1;
    listenerRequest.m_listener.m_enable = true;
    m_controlService->ListenerControl(listenerRequest, listenerResponse, &authentication);
    ASSERT_TRUE(listenerResponse.m_result.m_success.asBool())
        << listenerResponse.m_result.m_description.asString();

    CListenerControl listRequest;
    listRequest.m_action = "list";
    CListenerControlResponse listed;
    m_controlService->ListenerControl(listRequest, listed, &authentication);
    const auto addedListener = ranges::find_if(listed.m_list, [listenerPort](const auto& listener)
    {
        return listener.m_port.asInteger() == listenerPort;
    });
    ASSERT_NE(addedListener, listed.m_list.end());
    CListenerControl removeListener;
    removeListener.m_action = "remove";
    removeListener.m_listener = *addedListener;
    m_controlService->ListenerControl(removeListener, listenerResponse, &authentication);
    ASSERT_TRUE(listenerResponse.m_result.m_success.asBool())
        << listenerResponse.m_result.m_description.asString();

    // Starting and stopping the server.
    CServerControl serverRequest;
    CServerControlResponse serverResponse;
    serverRequest.m_action = "stop";
    m_controlService->ServerControl(serverRequest, serverResponse, &authentication);
    ASSERT_TRUE(serverResponse.m_result.m_success.asBool());
    serverRequest.m_action = "start";
    m_controlService->ServerControl(serverRequest, serverResponse, &authentication);
    ASSERT_TRUE(serverResponse.m_result.m_success.asBool());

    const auto lines = newLines(m_auditPath, start);
    const auto expectEvent = [&lines](const string& operation, const string& target, const string& result = "success")
    {
        const auto found = ranges::any_of(lines, [&](const string& line)
        {
            return hasField(line, "operation", operation) &&
                   hasField(line, "target", target) &&
                   hasField(line, "result", result) &&
                   hasField(line, "user", "admin") &&
                   hasField(line, "source_address", "198.51.100.10");
        });
        EXPECT_TRUE(found) << "missing audit event " << operation << " / " << target << " / " << result
                           << " in:\n" << joinLines(lines);
    };
    expectEvent("user.add", userName);
    expectEvent("user.modify", userName);
    expectEvent("user.remove", userName);
    expectEvent("group.add", groupName);
    expectEvent("permissions.add", groupName + " subscribe audit/#");
    expectEvent("permissions.remove", "rule " + to_string(ruleId));
    expectEvent("group.remove", groupName);
    expectEvent("listener.add", "audit-listener (port " + to_string(listenerPort) + ")");
    expectEvent("listener.remove", "audit-listener (port " + to_string(listenerPort) + ")");
    expectEvent("server.stop", "primary");
    expectEvent("server.start", "primary");
}

TEST_F(XMQ_AuditLogTests, auditControlReadsValidatesAndSavesSettings)
{
    auto authentication = signIn("198.51.100.11");

    CAuditControl getRequest;
    getRequest.m_action = "get";
    CAuditControlResponse current;
    m_controlService->AuditControl(getRequest, current, &authentication);
    ASSERT_TRUE(current.m_result.m_success.asBool()) << current.m_result.m_description.asString();
    EXPECT_TRUE(current.m_settings.m_enabled.asBool());
    EXPECT_STREQ(m_auditPath.string().c_str(), current.m_settings.m_path.asString().c_str());

    CAuditControl invalid;
    invalid.m_action = "set";
    invalid.m_settings.m_enabled = true;
    invalid.m_settings.m_path = m_auditPath.string().c_str();
    invalid.m_settings.m_keep_days = -1;
    CAuditControlResponse refused;
    m_controlService->AuditControl(invalid, refused, &authentication);
    EXPECT_FALSE(refused.m_result.m_success.asBool());
    EXPECT_NE(refused.m_result.m_description.asString().find("audit.keep_days"), string::npos);

    const auto newPath = m_directory / "moved" / "audit.log";
    CAuditControl setRequest;
    setRequest.m_action = "set";
    setRequest.m_settings.m_enabled = true;
    setRequest.m_settings.m_path = newPath.string().c_str();
    setRequest.m_settings.m_keep_days = 3;
    CAuditControlResponse applied;
    m_controlService->AuditControl(setRequest, applied, &authentication);
    ASSERT_TRUE(applied.m_result.m_success.asBool()) << applied.m_result.m_description.asString();
    EXPECT_STREQ(newPath.string().c_str(), applied.m_settings.m_path.asString().c_str());
    EXPECT_EQ(3, applied.m_settings.m_keep_days.asInteger());
    EXPECT_STREQ(newPath.string().c_str(), server()->getSettings()->auditFilePath().string().c_str());
    EXPECT_TRUE(filesystem::exists(newPath));

    // The settings change itself is recorded in the new audit file and survives a reload.
    const auto lines = readLines(newPath);
    EXPECT_FALSE(lines.empty());
    EXPECT_NE(lines.back().find("\"operation\":\"audit.set\""), string::npos);
    EXPECT_TRUE(hasField(lines.back(), "source_address", "198.51.100.11"));

    // Leave the shared fixture's configuration as this test found it.
    CAuditControl restore;
    restore.m_action = "set";
    restore.m_settings = m_savedAudit;
    CAuditControlResponse restored;
    m_controlService->AuditControl(restore, restored, &authentication);
    EXPECT_TRUE(restored.m_result.m_success.asBool());
}

TEST_F(XMQ_AuditLogTests, unavailableAuditLogRefusesChangesAndSignIn)
{
    auto authentication = signIn();
    const auto settings = server()->getSettings();
    const auto savedPath = settings->m_audit.m_path;

    // A directory where the audit file should be cannot be written: the action must be refused
    // before it changes anything, and the failure names the audit destination.
    settings->m_audit.m_path = m_directory.string().c_str();
    const string userName = "blocked-user";

    CUser user;
    user.m_username = userName.c_str();
    user.m_password = "Password-1!";
    user.m_is_enabled = true;
    CUserControl input;
    input.m_action = "add";
    input.m_user = user;
    CUserControlResponse output;
    m_controlService->UserControl(input, output, &authentication);
    EXPECT_FALSE(output.m_result.m_success.asBool());
    const string refusal(output.m_result.m_description.asString().c_str());
    EXPECT_NE(refusal.find("Audit log"), string::npos) << refusal;
    EXPECT_NE(refusal.find(m_directory.string()), string::npos) << refusal;

    bool created = false;
    for (const auto& account: settings->userManager().getUsers("", false))
    {
        if (account.m_username.asString() == userName)
        {
            created = true;
        }
    }
    EXPECT_FALSE(created) << "an action was applied although its audit record could not be written";

    // Sign-in is fail-closed too: a session cannot start without its success record.
    CLogin login;
    login.m_username = "admin";
    login.m_password = "admin";
    CLoginResponse loginOutput;
    try
    {
        m_controlService->Login(login, loginOutput, nullptr);
        FAIL() << "a sign-in without an audit record answered with a session";
    }
    catch (const sptk::HTTPException& e)
    {
        EXPECT_EQ(401U, e.statusCode()) << e.what();
        EXPECT_NE(string::npos, string(e.message()).find("Audit log")) << e.what();
    }

    // The restored destination accepts records again; the refused add was not applied, so this
    // one creates the account.
    settings->m_audit.m_path = savedPath;
    input.m_action = "add";
    m_controlService->UserControl(input, output, &authentication);
    ASSERT_TRUE(output.m_result.m_success.asBool()) << output.m_result.m_description.asString();
    input.m_action = "remove";
    m_controlService->UserControl(input, output, &authentication);
    ASSERT_TRUE(output.m_result.m_success.asBool()) << output.m_result.m_description.asString();
}

TEST_F(XMQ_AuditLogTests, traceActionsAreRecorded)
{
    m_controller->setTraceManager(make_shared<TraceManager>(m_directory / "traces"));
    auto authentication = signIn();

    CTraceControl create;
    create.m_action = "create";
    create.m_settings.m_client_id = "c1";
    create.m_settings.m_topic_filter = "sensors/#";
    create.m_settings.m_packet_types = "PUBLISH,SUBSCRIBE";
    create.m_settings.m_max_seconds = 60;
    create.m_settings.m_max_bytes = 2048;
    CTraceControlResponse created;
    m_controlService->TraceControl(create, created, &authentication);
    ASSERT_TRUE(created.m_result.m_success.asBool()) << created.m_result.m_description.asString();
    const string id(created.m_recording.m_id.asString().c_str());
    ASSERT_TRUE(id.starts_with("trace-"));
    ASSERT_TRUE(created.m_recording.m_active.asBool());

    CTraceControl list;
    list.m_action = "list";
    CTraceControlResponse listed;
    m_controlService->TraceControl(list, listed, &authentication);
    ASSERT_TRUE(listed.m_result.m_success.asBool()) << listed.m_result.m_description.asString();
    ASSERT_EQ(1U, listed.m_recordings.size());
    EXPECT_STREQ(id.c_str(), listed.m_recordings[0].m_id.asString().c_str());

    CTraceControl stop;
    stop.m_action = "stop";
    stop.m_id = id.c_str();
    CTraceControlResponse stopped;
    m_controlService->TraceControl(stop, stopped, &authentication);
    ASSERT_TRUE(stopped.m_result.m_success.asBool()) << stopped.m_result.m_description.asString();
    EXPECT_FALSE(stopped.m_recording.m_active.asBool());
    EXPECT_STREQ("user", stopped.m_recording.m_end_reason.asString().c_str());

    CTraceControl download;
    download.m_action = "download";
    download.m_id = id.c_str();
    CTraceControlResponse downloaded;
    m_controlService->TraceControl(download, downloaded, &authentication);
    ASSERT_TRUE(downloaded.m_result.m_success.asBool()) << downloaded.m_result.m_description.asString();
    EXPECT_FALSE(downloaded.m_file_name.asString().empty());

    CTraceControl remove;
    remove.m_action = "delete";
    remove.m_id = id.c_str();
    CTraceControlResponse removed;
    m_controlService->TraceControl(remove, removed, &authentication);
    ASSERT_TRUE(removed.m_result.m_success.asBool()) << removed.m_result.m_description.asString();

    CTraceControl missing;
    missing.m_action = "stop";
    missing.m_id = "trace-missing";
    CTraceControlResponse refused;
    m_controlService->TraceControl(missing, refused, &authentication);
    EXPECT_FALSE(refused.m_result.m_success.asBool());

    const auto lines = readLines(m_auditPath);
    const auto hasEvent = [&lines](const string& operation, const string& target, const string& result)
    {
        return ranges::any_of(lines, [&](const string& line)
        {
            return hasField(line, "operation", operation) && hasField(line, "target", target) &&
                   hasField(line, "result", result);
        });
    };
    EXPECT_TRUE(hasEvent("trace.create", id, "success"));
    EXPECT_TRUE(hasEvent("trace.stop", id, "success"));
    EXPECT_TRUE(hasEvent("trace.download", id, "success"));
    EXPECT_TRUE(hasEvent("trace.delete", id, "success"));
    EXPECT_TRUE(hasEvent("trace.stop", "trace-missing", "failure"));
}

TEST_F(XMQ_AuditLogTests, diagnosticArchiveIsBase64EncodedAndAudited)
{
    auto authentication = signIn();
    const string payload("PK\x03\x04payload", 11);
    m_controller->setDiagnosticArchive(payload, "diagnostics-node-a.zip");

    CGetDiagnosticArchive query;
    CGetDiagnosticArchiveResponse response;
    m_controlService->GetDiagnosticArchive(query, response, &authentication);
    ASSERT_TRUE(response.m_result.m_success.asBool()) << response.m_result.m_description.asString();
    EXPECT_STREQ("diagnostics-node-a.zip", response.m_file_name.asString().c_str());
    EXPECT_EQ(11, response.m_size_bytes.asInteger());

    Buffer decoded;
    Base64::decode(decoded, response.m_content.asString());
    EXPECT_EQ(payload, string(decoded.c_str(), decoded.bytes()));

    const auto lines = readLines(m_auditPath);
    EXPECT_TRUE(ranges::any_of(lines, [](const string& line)
    {
        return hasField(line, "operation", "diagnostic.download") &&
               hasField(line, "target", "diagnostics-node-a.zip") &&
               hasField(line, "result", "success");
    }));
}

TEST_F(XMQ_AuditLogTests, backupAndTemplateArchivesAreBase64EncodedAndAudited)
{
    auto authentication = signIn();
    const string backupPayload = string("PK\x03\x04", 4) + "backup";
    const string templatePayload = string("PK\x03\x04", 4) + "template";
    m_controller->setBackupArchive(backupPayload, "xmq-backup-node-a.zip");
    m_controller->setTemplateArchive(templatePayload, "xmq-template-node-a.zip");

    CGetBackupArchive backupQuery;
    CGetBackupArchiveResponse backupResponse;
    m_controlService->GetBackupArchive(backupQuery, backupResponse, &authentication);
    ASSERT_TRUE(backupResponse.m_result.m_success.asBool()) << backupResponse.m_result.m_description.asString();
    EXPECT_STREQ("xmq-backup-node-a.zip", backupResponse.m_file_name.asString().c_str());
    EXPECT_EQ(10, backupResponse.m_size_bytes.asInteger());
    Buffer decodedBackup;
    Base64::decode(decodedBackup, backupResponse.m_content.asString());
    EXPECT_EQ(backupPayload, string(decodedBackup.c_str(), decodedBackup.bytes()));

    CGetTemplateArchive templateQuery;
    CGetTemplateArchiveResponse templateResponse;
    m_controlService->GetTemplateArchive(templateQuery, templateResponse, &authentication);
    ASSERT_TRUE(templateResponse.m_result.m_success.asBool()) << templateResponse.m_result.m_description.asString();
    EXPECT_STREQ("xmq-template-node-a.zip", templateResponse.m_file_name.asString().c_str());
    EXPECT_EQ(12, templateResponse.m_size_bytes.asInteger());
    Buffer decodedTemplate;
    Base64::decode(decodedTemplate, templateResponse.m_content.asString());
    EXPECT_EQ(templatePayload, string(decodedTemplate.c_str(), decodedTemplate.bytes()));

    const auto lines = readLines(m_auditPath);
    EXPECT_TRUE(ranges::any_of(lines, [](const string& line)
    {
        return hasField(line, "operation", "backup.create") &&
               hasField(line, "target", "xmq-backup-node-a.zip") &&
               hasField(line, "result", "success");
    }));
    EXPECT_TRUE(ranges::any_of(lines, [](const string& line)
    {
        return hasField(line, "operation", "template.create") &&
               hasField(line, "target", "xmq-template-node-a.zip") &&
               hasField(line, "result", "success");
    }));
}

TEST_F(XMQ_AuditLogTests, backupAndTemplateCanBeSavedIntoADirectoryWithChosenName)
{
    auto authentication = signIn();
    const auto directory = testDirectory("backup_save");
    struct Cleanup
    {
        filesystem::path path;
        ~Cleanup() { error_code ignored; filesystem::remove_all(path, ignored); }
    } cleanup {directory};

    const string backupPayload = string("PK\x03\x04", 4) + "backup-file";
    const string templatePayload = string("PK\x03\x04", 4) + "template-file";
    m_controller->setBackupArchive(backupPayload, "generated-backup.zip");
    m_controller->setTemplateArchive(templatePayload, "generated-template.zip");

    {
        CGetBackupArchive query;
        query.m_directory = String(directory.string().c_str());
        CGetBackupArchiveResponse response;
        m_controlService->GetBackupArchive(query, response, &authentication);
        ASSERT_TRUE(response.m_result.m_success.asBool()) << response.m_result.m_description.asString();
        EXPECT_STREQ("generated-backup.zip", response.m_file_name.asString().c_str());
        EXPECT_EQ(0, response.m_content.asString().length());
        const auto filePath = filesystem::path(response.m_file_path.asString().c_str());
        EXPECT_EQ((directory / "generated-backup.zip").lexically_normal(), filePath.lexically_normal());
        EXPECT_EQ(backupPayload, readText(filePath));
        EXPECT_EQ(15, response.m_size_bytes.asInteger());
    }
    {
        CGetTemplateArchive query;
        query.m_directory = String(directory.string().c_str());
        query.m_name = String("chosen-template.zip");
        CGetTemplateArchiveResponse response;
        m_controlService->GetTemplateArchive(query, response, &authentication);
        ASSERT_TRUE(response.m_result.m_success.asBool()) << response.m_result.m_description.asString();
        EXPECT_STREQ("chosen-template.zip", response.m_file_name.asString().c_str());
        const auto filePath = filesystem::path(response.m_file_path.asString().c_str());
        EXPECT_EQ((directory / "chosen-template.zip").lexically_normal(), filePath.lexically_normal());
        EXPECT_EQ(templatePayload, readText(filePath));
    }

    const auto lines = readLines(m_auditPath);
    const auto backupPath = (directory / "generated-backup.zip").lexically_normal().string();
    EXPECT_TRUE(ranges::any_of(lines, [&](const string& line)
    {
        return hasField(line, "operation", "backup.create") &&
               hasField(line, "target", backupPath) &&
               hasField(line, "result", "success");
    }));
    const auto templatePath = (directory / "chosen-template.zip").lexically_normal().string();
    EXPECT_TRUE(ranges::any_of(lines, [&](const string& line)
    {
        return hasField(line, "operation", "template.create") &&
               hasField(line, "target", templatePath) &&
               hasField(line, "result", "success");
    }));

    CGetBackupDefaults query;
    CGetBackupDefaultsResponse response;
    m_controlService->GetBackupDefaults(query, response, &authentication);
    ASSERT_TRUE(response.m_result.m_success.asBool()) << response.m_result.m_description.asString();
    EXPECT_TRUE(response.m_backup_name.asString().starts_with("xmq-backup-"));
    EXPECT_TRUE(response.m_template_name.asString().starts_with("xmq-template-"));
    EXPECT_NE("", response.m_directory.asString().c_str());
}

TEST_F(XMQ_AuditLogTests, pauseResumeReloadAndRestoreAreAvailableAndAudited)
{
    auto authentication = signIn();
    {
        CServerControl pause;
        pause.m_action = "pause";
        CServerControlResponse response;
        m_controlService->ServerControl(pause, response, &authentication);
        ASSERT_TRUE(response.m_result.m_success.asBool()) << response.m_result.m_description.asString();
        EXPECT_TRUE(m_controller->isMqttPaused());
    }
    {
        // Configuration changes are refused while MQTT is paused.
        CAuditControl control;
        control.m_action = "set";
        CAudit settings;
        settings.m_enabled = true;
        settings.m_path = "other.log";
        control.m_settings = settings;
        CAuditControlResponse response;
        m_controlService->AuditControl(control, response, &authentication);
        EXPECT_FALSE(response.m_result.m_success.asBool());
        EXPECT_NE(string::npos, string(response.m_result.m_description.asString().c_str()).find("paused"));
    }
    {
        CServerControl resume;
        resume.m_action = "resume";
        CServerControlResponse response;
        m_controlService->ServerControl(resume, response, &authentication);
        ASSERT_TRUE(response.m_result.m_success.asBool()) << response.m_result.m_description.asString();
        EXPECT_FALSE(m_controller->isMqttPaused());
    }
    {
        CServerControl reload;
        reload.m_action = "reload-configuration";
        CServerControlResponse response;
        m_controlService->ServerControl(reload, response, &authentication);
        ASSERT_TRUE(response.m_result.m_success.asBool()) << response.m_result.m_description.asString();
        EXPECT_EQ(1, m_controller->reloads());
    }
    {
        const string payload = string("PK\x03\x04", 4) + "restore";
        Buffer source(payload.c_str(), payload.size());
        String encoded;
        Base64::encode(encoded, source);
        CRestoreBackup restore;
        restore.m_content = encoded;
        restore.m_data_mode = "restore";
        CRestoreBackupResponse response;
        m_controlService->RestoreBackup(restore, response, &authentication);
        ASSERT_TRUE(response.m_result.m_success.asBool()) << response.m_result.m_description.asString();
        EXPECT_EQ(1, m_controller->restores());
        EXPECT_NE("", response.m_message.asString().c_str());
    }
    {
        const auto directory = testDirectory("restore_source");
        const auto file = directory / "chosen-backup.zip";
        Buffer("PK\x03\x04" "file-backup", 15).saveToFile(file);
        CRestoreBackup restore;
        restore.m_directory = directory.string().c_str();
        restore.m_name = "chosen-backup.zip";
        restore.m_data_mode = "preserve";
        CRestoreBackupResponse response;
        m_controlService->RestoreBackup(restore, response, &authentication);
        ASSERT_TRUE(response.m_result.m_success.asBool()) << response.m_result.m_description.asString();
        EXPECT_EQ(2, m_controller->restores());
    }
    const auto lines = readLines(m_auditPath);
    for (const auto* operation: {"server.pause", "server.resume", "server.reload-configuration", "backup.restore"})
    {
        EXPECT_TRUE(ranges::any_of(lines, [&](const string& line)
        {
            return hasField(line, "operation", operation) && hasField(line, "result", "success");
        })) << operation;
    }
}

// Permission refusals and role changes are security decisions and stay in the audit trail: who was
// refused what permission, and who changed which group's permissions.
TEST_F(XMQ_AuditLogTests, permissionRefusalsAndRoleChangesAreRecorded)
{
    auto& users = server()->getSettings()->userManager();
    const string suffix = to_string(chrono::steady_clock::now().time_since_epoch().count());
    const string groupName = "audit-readers-" + suffix;
    const string username = "audit-reader-" + suffix;
    users.addGroup(String(groupName.c_str()));
    users.setGroupPermissions(String(groupName.c_str()), Strings {"read_state"});
    CUser account;
    account.m_username = username.c_str();
    account.m_password = "Reader-Pass1!";
    account.m_is_enabled = true;
    users.addUserWithGroups(account, Strings {"Default", String(groupName.c_str())});
    struct Cleanup
    {
        UserManager& users;
        string       username;
        string       group;
        ~Cleanup()
        {
            try
            {
                if (users.hasUser(username)) users.removeUser(users.findUser(username));
                if (users.hasGroup(group)) users.removeGroup(String(group.c_str()));
            }
            catch (const std::exception&)
            {
            }
        }
    } cleanup {users, username, groupName};

    CLogin loginRequest;
    loginRequest.m_username = username.c_str();
    loginRequest.m_password = "Reader-Pass1!";
    CLoginResponse loginResponse;
    m_controlService->Login(loginRequest, loginResponse, nullptr);
    ASSERT_TRUE(loginResponse.m_result.m_success.asBool())
        << loginResponse.m_result.m_description.asString();
    HttpAuthentication reader(("bearer " + string(loginResponse.m_token.asString().c_str())).c_str());

    CLimitsControl limits;
    limits.m_action = "get";
    CLimitsControlResponse limitsResponse;
    try
    {
        m_controlService->LimitsControl(limits, limitsResponse, &reader);
        FAIL() << "a call missing the needed permission answered with a success";
    }
    catch (const sptk::HTTPException& e)
    {
        EXPECT_EQ(403U, e.statusCode()) << e.what();
        EXPECT_NE(string::npos, string(e.message()).find("Permission denied")) << e.what();
    }

    auto admin = signIn("198.51.100.44");
    CUserGroupControl groupRequest;
    groupRequest.m_action = "update";
    groupRequest.m_group.m_name = groupName.c_str();
    for (const auto* permission: {"read_state", "backup"})
    {
        WSString entry;
        entry = permission;
        groupRequest.m_group.m_permissions.push_back(entry);
    }
    CUserGroupControlResponse groupResponse;
    m_controlService->UserGroupControl(groupRequest, groupResponse, &admin);
    ASSERT_TRUE(groupResponse.m_result.m_success.asBool())
        << groupResponse.m_result.m_description.asString();

    const auto lines = readLines(m_auditPath);
    const auto hasEvent = [&lines](const string& operation, const string& user, const string& result,
                                   const string& detailPart)
    {
        return ranges::any_of(lines, [&](const string& line)
        {
            return hasField(line, "operation", operation) && hasField(line, "user", user) &&
                   hasField(line, "result", result) &&
                   line.find("\"detail\":\"") != string::npos &&
                   line.find(detailPart) != string::npos;
        });
    };
    EXPECT_TRUE(hasEvent("LimitsControl", username, "failure", "missing permission: edit_config"))
        << joinLines(lines);
    EXPECT_TRUE(hasEvent("group.update", "admin", "success", "permissions: read_state,backup"))
        << joinLines(lines);
}

TEST_F(XMQ_AuditLogTests, sparkplugSettingsChangesAreRecorded)
{
    auto authentication = signIn("192.0.2.123");
    CSparkplugControl get;
    get.m_action = "get";
    CSparkplugControlResponse current;
    m_controlService->SparkplugControl(get, current, &authentication);
    ASSERT_TRUE(current.m_result.m_success.asBool()) << current.m_result.m_description.asString();
    const auto original = current.m_settings;

    const auto start = readLines(m_auditPath).size();
    CSparkplugControl set;
    set.m_action = "set";
    set.m_settings = original;
    set.m_settings.m_namespace = "audit-sparkplug-ns";
    CSparkplugControlResponse saved;
    m_controlService->SparkplugControl(set, saved, &authentication);
    ASSERT_TRUE(saved.m_result.m_success.asBool()) << saved.m_result.m_description.asString();

    const auto lines = readLines(m_auditPath);
    ASSERT_EQ(start + 1, lines.size());
    EXPECT_TRUE(hasField(lines[start], "operation", "sparkplug.set"));
    EXPECT_TRUE(hasField(lines[start], "target", "enabled=false,namespace=audit-sparkplug-ns,rewrite_ndeath_timestamp=false,validate_payloads=false,invalid_action=log,publish_json=false,fanout_metrics=false"))
        << lines[start];

    CSparkplugControl restore;
    restore.m_action = "set";
    restore.m_settings = original;
    CSparkplugControlResponse restored;
    m_controlService->SparkplugControl(restore, restored, &authentication);
    ASSERT_TRUE(restored.m_result.m_success.asBool()) << restored.m_result.m_description.asString();
}

TEST_F(XMQ_AuditLogTests, transformationPolicyMutationsAreRecorded)
{
    auto authentication = signIn("192.0.2.123");
    const auto start = readLines(m_auditPath).size();
    const string name = "audit-transformation-policy-" + to_string(chrono::steady_clock::now().time_since_epoch().count());

    CTransformationPolicyControl create;
    create.m_action = "create";
    create.m_name = name;
    create.m_topic_filter = "audit-transform/+";
    create.m_script = "return payload;";
    CTransformationPolicyControlResponse created;
    m_controlService->TransformationPolicyControl(create, created, &authentication);
    ASSERT_TRUE(created.m_result.m_success.asBool()) << created.m_result.m_description.asString();
    ASSERT_EQ(1U, created.m_list.size());
    const auto id = created.m_list[0].m_id.asInt64();

    CTransformationPolicyControl remove;
    remove.m_action = "delete";
    remove.m_id = id;
    CTransformationPolicyControlResponse removed;
    m_controlService->TransformationPolicyControl(remove, removed, &authentication);
    ASSERT_TRUE(removed.m_result.m_success.asBool()) << removed.m_result.m_description.asString();

    const auto lines = readLines(m_auditPath);
    ASSERT_EQ(start + 2, lines.size());
    EXPECT_TRUE(hasField(lines[start], "operation", "transformation_policy.create"));
    EXPECT_TRUE(hasField(lines[start], "target", name));
    EXPECT_TRUE(hasField(lines[start + 1], "operation", "transformation_policy.delete"));
    EXPECT_TRUE(hasField(lines[start + 1], "target", name));
}

TEST_F(XMQ_AuditLogTests, behaviourPolicyMutationsAreRecorded)
{
    auto authentication = signIn("192.0.2.123");
    const auto start = readLines(m_auditPath).size();
    const string name = "audit-behaviour-policy-" + to_string(chrono::steady_clock::now().time_since_epoch().count());

    CBehaviourPolicyControl create;
    create.m_action = "create";
    create.m_name = name;
    create.m_kind = "duplicate";
    create.m_policy_action = "silent";
    CBehaviourPolicyControlResponse created;
    m_controlService->BehaviourPolicyControl(create, created, &authentication);
    ASSERT_TRUE(created.m_result.m_success.asBool()) << created.m_result.m_description.asString();
    ASSERT_EQ(1U, created.m_list.size());
    const auto id = created.m_list[0].m_id.asInt64();

    CBehaviourPolicyControl remove;
    remove.m_action = "delete";
    remove.m_id = id;
    CBehaviourPolicyControlResponse removed;
    m_controlService->BehaviourPolicyControl(remove, removed, &authentication);
    ASSERT_TRUE(removed.m_result.m_success.asBool()) << removed.m_result.m_description.asString();

    const auto lines = readLines(m_auditPath);
    ASSERT_EQ(start + 2, lines.size());
    EXPECT_TRUE(hasField(lines[start], "operation", "behaviour_policy.create"));
    EXPECT_TRUE(hasField(lines[start], "target", name));
    EXPECT_TRUE(hasField(lines[start + 1], "operation", "behaviour_policy.delete"));
    EXPECT_TRUE(hasField(lines[start + 1], "target", name));
}
