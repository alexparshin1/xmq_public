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

#include "ControlServiceTests.h"
#include "server/Settings/AdminPermissions.h"
#include "server/ManagementAuth.h"
#include "service/CClusterControl.h"
#include "service/CClusterControlResponse.h"
#include "service/CHistoryControl.h"
#include "service/CHistoryControlResponse.h"
#include "service/CPersistenceControl.h"
#include "service/CPersistenceControlResponse.h"
#include "service/CServerControl.h"
#include "service/CServerControlResponse.h"
#include "service/CGetStatistics.h"
#include "service/CGetStatisticsResponse.h"
#include "service/CLimitsControl.h"
#include "service/CLimitsControlResponse.h"
#include "service/CLogin.h"
#include "service/CLoginResponse.h"
#include "service/CMosquittoImportControl.h"
#include "service/CMosquittoImportControlResponse.h"
#include "service/CUserControl.h"
#include "service/CUserControlResponse.h"
#include "service/CUserGroupControl.h"
#include "service/CUserGroupControlResponse.h"

#include <gtest/gtest.h>
#include <sptk5/JWT.h>
#include <sptk5/xdoc/Node.h>

#include <chrono>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <algorithm>
#include <ranges>
#include <vector>

using namespace std;
using namespace sptk;
using namespace xmq;

namespace {

std::string makeHsJwt(const std::string& secret, const std::string& issuer,
                      const std::string& username, const std::vector<std::string>& groups,
                      const int64_t expiresAt)
{
    JWT jwt;
    jwt.set_alg(JWT::Algorithm::HS256, String(secret.c_str()));
    jwt.key = String(secret.c_str());
    jwt.set("iss", String(issuer.c_str()));
    jwt.set("exp", expiresAt);
    jwt.set("preferred_username", String(username.c_str()));
    jwt.set("sub", String(username.c_str()));
    const auto groupsNode = jwt.grants.root()->pushNode("groups", xdoc::Node::Type::Array);
    for (const auto& group: groups)
    {
        groupsNode->pushValue(String(group.c_str()));
    }
    stringstream output;
    jwt.encode(output);
    return output.str();
}

std::set<std::string> permissionSet(const CLoginResponse& response)
{
    std::set<std::string> result;
    for (const auto& permission: response.m_permissions)
    {
        result.insert(permission.asString().c_str());
    }
    return result;
}

CLoginResponse localLogin(xmq::ControlService& service, const std::string& username, const std::string& password)
{
    CLogin request;
    request.m_username = username.c_str();
    request.m_password = password.c_str();
    CLoginResponse response;
    service.Login(request, response, nullptr);
    return response;
}

} // namespace

class XMQ_ManagementAuthTests : public XMQ_ControlServiceTests
{
protected:
    CManagementAuth m_savedManagementAuth;
    std::vector<std::string> m_usersToRemove;
    std::vector<std::string> m_groupsToRemove;

    void SetUp() override
    {
        XMQ_ControlServiceTests::SetUp();
        m_savedManagementAuth = server()->getSettings()->m_management_auth;
    }

    void TearDown() override
    {
        if (const auto running = server())
        {
            auto& settings = *running->getSettings();
            settings.m_management_auth = m_savedManagementAuth;
            auto& users = settings.userManager();
            for (const auto& username: m_usersToRemove)
            {
                try
                {
                    if (users.hasUser(username))
                    {
                        users.removeUser(users.findUser(username));
                    }
                }
                catch (const std::exception&)
                {
                }
            }
            for (const auto& group: m_groupsToRemove)
            {
                try
                {
                    if (users.hasGroup(group))
                    {
                        users.removeGroup(String(group.c_str()));
                    }
                }
                catch (const std::exception&)
                {
                }
            }
        }
        XMQ_ControlServiceTests::TearDown();
    }

    CManagementAuth& config()
    {
        return server()->getSettings()->m_management_auth;
    }

    static std::string uniqueName(const char* prefix)
    {
        static unsigned long long counter {0};
        const auto stamp = chrono::steady_clock::now().time_since_epoch().count();
        return std::string(prefix) + "-" + to_string(stamp) + "-" + to_string(++counter);
    }

    CUserGroupControlResponse updateGroup(const std::string& authorizationToken, const std::string& name,
                                          const std::vector<std::string>& permissions,
                                          const std::string& action = "update")
    {
        CUserGroupControl request;
        request.m_action = action.c_str();
        request.m_group.m_name = name.c_str();
        for (const auto& permission: permissions)
        {
            WSString entry;
            entry = permission.c_str();
            request.m_group.m_permissions.push_back(entry);
        }
        CUserGroupControlResponse response;
        HttpAuthentication authentication(("bearer " + authorizationToken).c_str());
        m_controlService->UserGroupControl(request, response, &authentication);
        return response;
    }

    std::string addAccount(const std::string& username, const std::string& password,
                           const std::vector<std::string>& groups)
    {
        auto& users = server()->getSettings()->userManager();
        CUser account;
        account.m_username = username.c_str();
        account.m_password = password.c_str();
        account.m_is_enabled = true;
        Strings groupNames;
        for (const auto& group: groups)
        {
            groupNames.push_back(String(group.c_str()));
        }
        if (groupNames.empty())
        {
            users.addUser(account);
        }
        else
        {
            users.addUserWithGroups(account, groupNames);
        }
        m_usersToRemove.push_back(username);
        return username;
    }
};

TEST_F(XMQ_ManagementAuthTests, localAccountInReadOnlyGroupCanReadAndIsRefusedWrites)
{
    const auto groupName = uniqueName("readers");
    m_groupsToRemove.push_back(groupName);
    const auto username = uniqueName("reader");
    {
        auto& users = server()->getSettings()->userManager();
        users.addGroup(String(groupName.c_str()));
        users.setGroupPermissions(String(groupName.c_str()), Strings {"read_state"});
        addAccount(username, "Reader-Pass1!", {"Default", groupName});
    }

    const auto login = localLogin(*m_controlService, username, "Reader-Pass1!");
    ASSERT_TRUE(login.m_result.m_success.asBool()) << login.m_result.m_description.asString();
    EXPECT_EQ((std::set<std::string>{"read_state"}), permissionSet(login));
    HttpAuthentication authentication(("bearer " + string(login.m_token.asString().c_str())).c_str());

    CGetStatistics statisticsRequest;
    CGetStatisticsResponse statisticsResponse;
    m_controlService->GetStatistics(statisticsRequest, statisticsResponse, &authentication);
    ASSERT_TRUE(statisticsResponse.m_result.m_success.asBool())
        << statisticsResponse.m_result.m_description.asString();

    // The read-only Dashboard needs the broker state and the read-only settings it displays.
    CServerControl statusRequest;
    statusRequest.m_action = "status";
    CServerControlResponse statusResponse;
    m_controlService->ServerControl(statusRequest, statusResponse, &authentication);
    ASSERT_TRUE(statusResponse.m_result.m_success.asBool())
        << statusResponse.m_result.m_description.asString();

    CPersistenceControl persistenceRequest;
    persistenceRequest.m_action = "get";
    CPersistenceControlResponse persistenceResponse;
    m_controlService->PersistenceControl(persistenceRequest, persistenceResponse, &authentication);
    ASSERT_TRUE(persistenceResponse.m_result.m_success.asBool())
        << persistenceResponse.m_result.m_description.asString();

    CHistoryControl historyRequest;
    historyRequest.m_action = "get";
    CHistoryControlResponse historyResponse;
    m_controlService->HistoryControl(historyRequest, historyResponse, &authentication);
    ASSERT_TRUE(historyResponse.m_result.m_success.asBool())
        << historyResponse.m_result.m_description.asString();

    CClusterControl clusterRequest;
    clusterRequest.m_action = "get";
    CClusterControlResponse clusterResponse;
    m_controlService->ClusterControl(clusterRequest, clusterResponse, &authentication);
    ASSERT_TRUE(clusterResponse.m_result.m_success.asBool())
        << clusterResponse.m_result.m_description.asString();

    const auto expectRefusal = [](auto&& call, const std::string& permission)
    {
        try
        {
            call();
            FAIL() << "a call missing the needed permission answered with a success";
        }
        catch (const sptk::HTTPException& e)
        {
            EXPECT_EQ(403U, e.statusCode()) << e.what();
            const std::string refusal(e.message().c_str());
            EXPECT_NE(std::string::npos, refusal.find("Permission denied")) << refusal;
            EXPECT_NE(std::string::npos, refusal.find(permission)) << refusal;
        }
    };

    CLimitsControl limitsRequest;
    limitsRequest.m_action = "get";
    CLimitsControlResponse limitsResponse;
    expectRefusal([&] { m_controlService->LimitsControl(limitsRequest, limitsResponse, &authentication); },
                  "edit_config");

    CServerControl stopRequest;
    stopRequest.m_action = "stop";
    CServerControlResponse stopResponse;
    expectRefusal([&] { m_controlService->ServerControl(stopRequest, stopResponse, &authentication); },
                  "manage_server");

    persistenceRequest.m_action = "set";
    expectRefusal([&] { m_controlService->PersistenceControl(persistenceRequest, persistenceResponse, &authentication); },
                  "edit_config");

    historyRequest.m_action = "set";
    expectRefusal([&] { m_controlService->HistoryControl(historyRequest, historyResponse, &authentication); },
                  "manage_extensions");

    clusterRequest.m_action = "enable";
    expectRefusal([&] { m_controlService->ClusterControl(clusterRequest, clusterResponse, &authentication); },
                  "manage_cluster");

    // Granting the permission to the same group applies to the live session at once, because
    // local permissions are resolved from the group definitions on every call.
    auto& users = server()->getSettings()->userManager();
    users.setGroupPermissions(String(groupName.c_str()), Strings {"read_state", "edit_config"});
    CLimitsControl getRequest;
    getRequest.m_action = "get";
    CLimitsControlResponse getResponse;
    m_controlService->LimitsControl(getRequest, getResponse, &authentication);
    EXPECT_TRUE(getResponse.m_result.m_success.asBool())
        << getResponse.m_result.m_description.asString();

    // Editing configuration does not grant control of the running broker, and the separate
    // manage_server permission does not require edit_config.
    CServerControl pauseRequest;
    pauseRequest.m_action = "pause";
    CServerControlResponse pauseResponse;
    expectRefusal([&] { m_controlService->ServerControl(pauseRequest, pauseResponse, &authentication); },
                  "manage_server");
    users.setGroupPermissions(String(groupName.c_str()), Strings {"read_state", "manage_server"});
    m_controlService->ServerControl(pauseRequest, pauseResponse, &authentication);
    EXPECT_TRUE(pauseResponse.m_result.m_success.asBool())
        << pauseResponse.m_result.m_description.asString();
}

TEST_F(XMQ_ManagementAuthTests, administratorCanEditGroupPermissionsThroughTheInterface)
{
    const auto adminToken = Login("admin", "admin");
    HttpAuthentication authentication(("bearer " + adminToken).c_str());
    const auto groupName = uniqueName("operators");
    m_groupsToRemove.push_back(groupName);

    const auto added = updateGroup(adminToken, groupName, {"read_state", "manage_sessions"}, "add");
    ASSERT_TRUE(added.m_result.m_success.asBool()) << added.m_result.m_description.asString();

    CUserGroupControl listRequest;
    listRequest.m_action = "list";
    CUserGroupControlResponse listed;
    m_controlService->UserGroupControl(listRequest, listed, &authentication);
    ASSERT_TRUE(listed.m_result.m_success.asBool()) << listed.m_result.m_description.asString();
    bool found = false;
    for (const auto& group: listed.m_list)
    {
        if (group.m_name.asString() == groupName)
        {
            found = true;
            std::set<std::string> permissions;
            for (const auto& permission: group.m_permissions)
            {
                permissions.insert(permission.asString().c_str());
            }
            EXPECT_EQ((std::set<std::string>{"read_state", "manage_sessions"}), permissions);
        }
    }
    EXPECT_TRUE(found) << "added group is missing from the list";

    const auto updated = updateGroup(adminToken, groupName, {"edit_config"});
    ASSERT_TRUE(updated.m_result.m_success.asBool()) << updated.m_result.m_description.asString();

    CUserGroupControl listAgain;
    listAgain.m_action = "list";
    CUserGroupControlResponse listedAgain;
    m_controlService->UserGroupControl(listAgain, listedAgain, &authentication);
    ASSERT_TRUE(listedAgain.m_result.m_success.asBool());
    for (const auto& group: listedAgain.m_list)
    {
        if (group.m_name.asString() == groupName)
        {
            std::set<std::string> permissions;
            for (const auto& permission: group.m_permissions)
            {
                permissions.insert(permission.asString().c_str());
            }
            EXPECT_EQ((std::set<std::string>{"edit_config"}), permissions);
        }
    }

    const auto unknown = updateGroup(adminToken, groupName, {"not_a_permission"});
    EXPECT_FALSE(unknown.m_result.m_success.asBool());
    EXPECT_NE(std::string::npos,
              std::string(unknown.m_result.m_description.asString().c_str()).find("Unknown administrative permission"));

    const auto adminEdit = updateGroup(adminToken, "Administrators", {"read_state"});
    EXPECT_FALSE(adminEdit.m_result.m_success.asBool());
}

TEST_F(XMQ_ManagementAuthTests, jwtTokenWithMappedAdminGroupSignsInWithoutLocalPassword)
{
    config().m_mode = "jwt";
    config().m_group_mappings = "xmq-admins => Administrators";
    config().m_jwt.m_algorithm = "HS256";
    config().m_jwt.m_secret = "management-jwt-secret";
    config().m_jwt.m_issuer = "https://idp.example";
    config().m_jwt.m_username_claim = "preferred_username";
    config().m_jwt.m_groups_claim = "groups";

    const auto username = uniqueName("sso-admin");
    m_usersToRemove.push_back(username);
    const auto idpToken = makeHsJwt("management-jwt-secret", "https://idp.example", username,
                                    {"xmq-admins"}, static_cast<int64_t>(time(nullptr)) + 300);

    CLogin request;
    request.m_username = "ignored-by-jwt";
    request.m_password = idpToken.c_str();
    CLoginResponse response;
    m_controlService->Login(request, response, nullptr);
    ASSERT_TRUE(response.m_result.m_success.asBool()) << response.m_result.m_description.asString();
    ASSERT_FALSE(response.m_token.asString().empty());
    const auto permissions = permissionSet(response);
    EXPECT_EQ(admin_permissions::all(), permissions);
    EXPECT_TRUE(server()->getSettings()->userManager().hasUser(username));
    EXPECT_FALSE(server()->getSettings()->userManager().hasPassword(username))
        << "an IdP-provisioned account must not acquire a local password";

    HttpAuthentication authentication(("bearer " + string(response.m_token.asString().c_str())).c_str());
    CGetStatistics statisticsRequest;
    CGetStatisticsResponse statisticsResponse;
    m_controlService->GetStatistics(statisticsRequest, statisticsResponse, &authentication);
    ASSERT_TRUE(statisticsResponse.m_result.m_success.asBool())
        << statisticsResponse.m_result.m_description.asString();

    CUserGroupControl listRequest;
    listRequest.m_action = "list";
    CUserGroupControlResponse listResponse;
    m_controlService->UserGroupControl(listRequest, listResponse, &authentication);
    ASSERT_TRUE(listResponse.m_result.m_success.asBool())
        << listResponse.m_result.m_description.asString();
}

TEST_F(XMQ_ManagementAuthTests, jwtBearerHeaderSignsInWithMappedReadOnlyGroup)
{
    const auto groupName = uniqueName("jwt-readers");
    m_groupsToRemove.push_back(groupName);
    auto& users = server()->getSettings()->userManager();
    users.addGroup(String(groupName.c_str()));
    users.setGroupPermissions(String(groupName.c_str()), Strings {"read_state"});

    config().m_mode = "jwt";
    config().m_group_mappings = "idp-readers => " + groupName;
    config().m_jwt.m_algorithm = "HS256";
    config().m_jwt.m_secret = "management-jwt-secret";
    config().m_jwt.m_issuer = "https://idp.example";
    config().m_jwt.m_username_claim = "preferred_username";
    config().m_jwt.m_groups_claim = "groups";

    const auto username = uniqueName("sso-reader");
    m_usersToRemove.push_back(username);
    const auto idpToken = makeHsJwt("management-jwt-secret", "https://idp.example", username,
                                    {"idp-readers"}, static_cast<int64_t>(time(nullptr)) + 300);

    HttpAuthentication idpAuthentication(("bearer " + idpToken).c_str());
    CLogin request;
    CLoginResponse response;
    m_controlService->Login(request, response, &idpAuthentication);
    ASSERT_TRUE(response.m_result.m_success.asBool()) << response.m_result.m_description.asString();
    EXPECT_EQ((std::set<std::string>{"read_state"}), permissionSet(response));

    HttpAuthentication authentication(("bearer " + string(response.m_token.asString().c_str())).c_str());
    CGetStatistics statisticsRequest;
    CGetStatisticsResponse statisticsResponse;
    m_controlService->GetStatistics(statisticsRequest, statisticsResponse, &authentication);
    ASSERT_TRUE(statisticsResponse.m_result.m_success.asBool())
        << statisticsResponse.m_result.m_description.asString();

    CLimitsControl limitsRequest;
    limitsRequest.m_action = "get";
    CLimitsControlResponse limitsResponse;
    try
    {
        m_controlService->LimitsControl(limitsRequest, limitsResponse, &authentication);
        FAIL() << "a call missing the needed permission answered with a success";
    }
    catch (const sptk::HTTPException& e)
    {
        EXPECT_EQ(403U, e.statusCode()) << e.what();
        EXPECT_NE(std::string::npos, string(e.message().c_str()).find("edit_config")) << e.what();
    }

    CUserControl userRequest;
    userRequest.m_action = "list";
    CUserControlResponse userResponse;
    try
    {
        m_controlService->UserControl(userRequest, userResponse, &authentication);
        FAIL() << "a call missing the needed permission answered with a success";
    }
    catch (const sptk::HTTPException& e)
    {
        EXPECT_EQ(403U, e.statusCode()) << e.what();
        EXPECT_NE(std::string::npos, string(e.message().c_str()).find("manage_users")) << e.what();
    }
}

TEST_F(XMQ_ManagementAuthTests, jwtRefusalsAreClearAndLeaveNoSession)
{
    config().m_mode = "jwt";
    config().m_group_mappings = "xmq-admins => Administrators";
    config().m_jwt.m_algorithm = "HS256";
    config().m_jwt.m_secret = "management-jwt-secret";
    config().m_jwt.m_issuer = "https://idp.example";

    const auto username = uniqueName("sso-bad");
    const auto tryLogin = [&](const std::string& token) -> std::string
    {
        CLogin request;
        request.m_password = token.c_str();
        CLoginResponse response;
        try
        {
            m_controlService->Login(request, response, nullptr);
        }
        catch (const sptk::HTTPException& e)
        {
            EXPECT_EQ(401U, e.statusCode()) << e.what();
            return string(e.message().c_str());
        }
        EXPECT_TRUE(false) << "a refused sign-in answered with a session";
        return std::string();
    };

    const auto wrongSignature = tryLogin(makeHsJwt("wrong-secret", "https://idp.example", username,
                                                   {"xmq-admins"}, static_cast<int64_t>(time(nullptr)) + 300));
    EXPECT_NE(std::string::npos, wrongSignature.find("JWT login failed")) << wrongSignature;

    const auto wrongIssuer = tryLogin(makeHsJwt("management-jwt-secret", "https://other.example", username,
                                                {"xmq-admins"}, static_cast<int64_t>(time(nullptr)) + 300));
    EXPECT_NE(std::string::npos, wrongIssuer.find("issuer")) << wrongIssuer;

    const auto expired = tryLogin(makeHsJwt("management-jwt-secret", "https://idp.example", username,
                                            {"xmq-admins"}, static_cast<int64_t>(time(nullptr)) - 60));
    EXPECT_NE(std::string::npos, expired.find("expired")) << expired;
    EXPECT_FALSE(server()->getSettings()->userManager().hasUser(username));
}

TEST_F(XMQ_ManagementAuthTests, jwtMappingToMissingGroupIsRefused)
{
    config().m_mode = "jwt";
    config().m_group_mappings = "xmq-admins => No Such Group";
    config().m_jwt.m_algorithm = "HS256";
    config().m_jwt.m_secret = "management-jwt-secret";
    config().m_jwt.m_issuer = "https://idp.example";

    const auto username = uniqueName("sso-missing-group");
    m_usersToRemove.push_back(username);
    const auto token = makeHsJwt("management-jwt-secret", "https://idp.example", username,
                                 {"xmq-admins"}, static_cast<int64_t>(time(nullptr)) + 300);
    CLogin request;
    request.m_password = token.c_str();
    CLoginResponse response;
    try
    {
        m_controlService->Login(request, response, nullptr);
        FAIL() << "a refused sign-in answered with a session";
    }
    catch (const sptk::HTTPException& e)
    {
        EXPECT_EQ(401U, e.statusCode()) << e.what();
        EXPECT_NE(std::string::npos, string(e.message().c_str()).find("Mapped XMQ group")) << e.what();
    }
}

// Optional integration case: a live directory is external. It runs when the environment names a
// directory and the test account described in the LDAP management authentication documentation.
TEST_F(XMQ_ManagementAuthTests, ldapGroupMappingSignsInAgainstALiveDirectory)
{
    const char* uri = getenv("XMQ_TEST_MANAGEMENT_LDAP_URI");
    const char* base = getenv("XMQ_TEST_MANAGEMENT_LDAP_BASE");
    const char* bindDn = getenv("XMQ_TEST_MANAGEMENT_LDAP_BIND_DN");
    const char* bindPassword = getenv("XMQ_TEST_MANAGEMENT_LDAP_BIND_PASSWORD");
    if (!uri || !*uri || !base || !*base)
    {
        GTEST_SKIP() << "Set XMQ_TEST_MANAGEMENT_LDAP_URI/BASE/BIND_DN/BIND_PASSWORD to run LDAP management login";
    }
    config().m_mode = "ldap";
    config().m_group_mappings = "cn=admins,ou=groups,dc=example,dc=org => Administrators";
    config().m_ldap.m_uri = uri;
    config().m_ldap.m_base = base;
    if (bindDn)
    {
        config().m_ldap.m_bind_dn = bindDn;
        config().m_ldap.m_bind_password = bindPassword ? bindPassword : "";
    }
    if (const char* ca = getenv("XMQ_TEST_MANAGEMENT_LDAP_CA"))
    {
        config().m_ldap.m_ca_file = ca;
    }
    if (const char* startTls = getenv("XMQ_TEST_MANAGEMENT_LDAP_STARTTLS"))
    {
        config().m_ldap.m_start_tls = string(startTls) == "1";
    }

    const auto login = localLogin(*m_controlService, "alice", "test-alice");
    ASSERT_TRUE(login.m_result.m_success.asBool()) << login.m_result.m_description.asString();
    // The directory login name is the XMQ account name.
    m_usersToRemove.push_back("alice");
    EXPECT_EQ(admin_permissions::all(), permissionSet(login));
}


TEST_F(XMQ_ManagementAuthTests, jwtLoginAuditRecordsSourceMappedGroupsAndFailure)
{
    const auto directory = filesystem::temp_directory_path() /
                           ("xmq_management_auth_audit_" + to_string(::getpid()) + "_" +
                            to_string(chrono::steady_clock::now().time_since_epoch().count()));
    error_code ignored;
    filesystem::remove_all(directory, ignored);
    filesystem::create_directories(directory);
    const auto auditPath = directory / "audit.log";
    const auto settings = server()->getSettings();
    const auto savedAudit = settings->m_audit;
    settings->m_audit.m_enabled = true;
    settings->m_audit.m_path = auditPath.string().c_str();
    settings->m_audit.m_keep_days = 0;

    config().m_mode = "jwt";
    config().m_group_mappings = "xmq-admins => Administrators";
    config().m_jwt.m_algorithm = "HS256";
    config().m_jwt.m_secret = "management-jwt-secret";
    config().m_jwt.m_issuer = "https://idp.example";

    const auto username = uniqueName("sso-audited");
    m_usersToRemove.push_back(username);
    const auto token = makeHsJwt("management-jwt-secret", "https://idp.example", username,
                                 {"xmq-admins"}, static_cast<int64_t>(time(nullptr)) + 300);
    CLogin successRequest;
    successRequest.m_password = token.c_str();
    CLoginResponse successResponse;
    m_controlService->Login(successRequest, successResponse, nullptr);
    ASSERT_TRUE(successResponse.m_result.m_success.asBool())
        << successResponse.m_result.m_description.asString();

    CLogin failedRequest;
    failedRequest.m_username = "unknown-sso";
    failedRequest.m_password = makeHsJwt("wrong-secret", "https://idp.example", username,
                                         {"xmq-admins"}, static_cast<int64_t>(time(nullptr)) + 300).c_str();
    CLoginResponse failedResponse;
    try
    {
        m_controlService->Login(failedRequest, failedResponse, nullptr);
        FAIL() << "a refused sign-in answered with a session";
    }
    catch (const sptk::HTTPException& e)
    {
        EXPECT_EQ(401U, e.statusCode()) << e.what();
    }

    vector<string> lines;
    {
        ifstream input(auditPath);
        string line;
        while (getline(input, line))
        {
            if (!line.empty()) lines.push_back(line);
        }
    }
    settings->m_audit = savedAudit;
    filesystem::remove_all(directory, ignored);

    const auto findLine = [&lines](const string& operation, const string& result)
    {
        return ranges::find_if(lines, [&](const string& line)
        {
            return line.find("\"operation\":\"" + operation + "\"") != string::npos &&
                   line.find("\"result\":\"" + result + "\"") != string::npos;
        });
    };
    const auto success = findLine("login", "success");
    ASSERT_TRUE(success != lines.end()) << (lines.empty() ? string("no audit lines") : lines.back());
    EXPECT_NE(string::npos, success->find("\"user\":\"" + username + "\"")) << *success;
    EXPECT_NE(string::npos, success->find("source=jwt")) << *success;
    EXPECT_NE(string::npos, success->find("groups=Administrators")) << *success;

    const auto failure = findLine("login", "failure");
    ASSERT_TRUE(failure != lines.end());
    EXPECT_NE(string::npos, failure->find("JWT login failed")) << *failure;
}

TEST_F(XMQ_ManagementAuthTests, ldapFailureIsClearAndLeavesNoSession)
{
    config().m_mode = "ldap";
    config().m_group_mappings = "cn=admins,ou=groups,dc=example,dc=org => Administrators";
    config().m_ldap.m_uri = "ldap://127.0.0.1:1";
    config().m_ldap.m_start_tls = true;
    config().m_ldap.m_base = "dc=example,dc=org";
    config().m_ldap.m_timeout_seconds = 1;

    CLogin emptyPassword;
    emptyPassword.m_username = "alice";
    CLoginResponse emptyResponse;
    try
    {
        m_controlService->Login(emptyPassword, emptyResponse, nullptr);
        FAIL() << "a refused sign-in answered with a session";
    }
    catch (const sptk::HTTPException& e)
    {
        EXPECT_EQ(401U, e.statusCode()) << e.what();
        const std::string emptyMessage(e.message().c_str());
        EXPECT_NE(std::string::npos, emptyMessage.find("LDAP login failed")) << emptyMessage;
    }

    CLogin unreachable;
    unreachable.m_username = "alice";
    unreachable.m_password = "test-alice";
    CLoginResponse unreachableResponse;
    try
    {
        m_controlService->Login(unreachable, unreachableResponse, nullptr);
        FAIL() << "a refused sign-in answered with a session";
    }
    catch (const sptk::HTTPException& e)
    {
        EXPECT_EQ(401U, e.statusCode()) << e.what();
        const std::string unreachableMessage(e.message().c_str());
        EXPECT_NE(std::string::npos, unreachableMessage.find("LDAP login failed")) << unreachableMessage;
    }
    EXPECT_FALSE(server()->getSettings()->userManager().hasUser("alice"));
}
