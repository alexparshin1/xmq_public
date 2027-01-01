/*
╔══════════════════════════════════════════════════════════════════════════════╗
║                       XMQ Message QUEUE                                      ║
╟──────────────────────────────────────────────────────────────────────────────╢
║  copyright            © 1999-2026 by Alexey Parshin                          ║
║  email                alexeyp@gmail.com                                      ║
║  code review                                                                 ║
╟──────────────────────────────────────────────────────────────────────────────╢
║  This Source Code Form is subject to the terms of the Mozilla Public         ║
║  License, v. 2.0. If a copy of the MPL was not distributed with this         ║
║  file, You can obtain one at https://mozilla.org/MPL/2.0/.                   ║
╚══════════════════════════════════════════════════════════════════════════════╝
*/

#include "ControlService.h"
#include "BackupArchive.h"
#include "ClientSession/ServerConnectionExt.h"
#include "ListenerKey.h"
#include "StateQuery.h"

#include "SelfSignedCertificate.h"
#include "ServerController.h"
#include "Settings/ClusterStore.h"
#include "Settings/Settings.h"
#include "Settings/AdminPermissions.h"
#include "Settings/PasswordHash.h"
#include "Settings/UserStore.h"
#include "ManagementAuth.h"
#include "Settings/PermissionsImport.h"
#include "Settings/PasswordImport.h"
#include "Settings/PasswordHash.h"
#include "Settings/AclRules.h"
#include "Settings/SchemaPolicyStore.h"
#include "Settings/BehaviourPolicyStore.h"
#include "Settings/TransformationPolicyStore.h"
#include "Settings/UriSecret.h"
#include "PublishSchemaPolicies.h"
#include "PublishTransformations.h"
#include "Cluster/Coordinator.h"
#include "Cluster/NodeIdentity.h"
#include "OSService.h"
#include "storage/RedisStorage.h"
#include "extension/webhook/SqlEngine.h"
#include "TlsMaterial.h"

#include <sptk5/Base64.h>
#include <sptk5/xdoc/Document.h>

#include <array>
#include <algorithm>
#include <map>
#include <optional>
#include <chrono>
#include <cctype>
#include <fstream>
#include <set>
#include <climits>
#include <ctime>
#include <regex>
#include <thread>
#ifndef _WIN32
#include <unistd.h>
#endif

#include "common/DirectoryNames.h"
#include "common/RedisCredentials.h"

#include <ranges>

using namespace std;
using namespace sptk;
using namespace xmq;

namespace {
/// Client network address carried by the request's authentication context, or empty if absent.
std::string auditSourceAddress(const HttpAuthentication* authentication)
{
    if (!authentication)
    {
        return {};
    }
    return std::string(authentication->remoteAddress().c_str());
}

std::string joinStrings(const Strings& values)
{
    std::string result;
    for (const auto& value: values)
    {
        if (!result.empty())
        {
            result += ',';
        }
        result += value.c_str();
    }
    return result;
}
} // namespace

ControlService::ControlService(IServerController* controller, SRedisStorage redisStorage)
    : m_controller(controller)
    , m_redisStorage(std::move(redisStorage))
{
}

SRedisStorage ControlService::redisStorage() const
{
    if (m_redisStorage)
    {
        return m_redisStorage;
    }
    if (const auto runningServer = server())
    {
        if (const auto redisStorage = runningServer->getRedisStorage())
        {
            return redisStorage;
        }
    }
    // URI-scoped operations take their endpoint from the call, never from this facade's own URL;
    // constructing it opens no connection. The broker is simply not running to supply its own.
    m_redisStorage = make_shared<RedisStorage>(URL("redis://localhost:6379"), server(), 1, false);
    return m_redisStorage;
}

Server* ControlService::server() const
{
    return m_controller->getServer();
}

const shared_ptr<Settings>& ControlService::getSettings() const
{
    return m_controller->getSettings();
}

Server& ControlService::requireServer() const
{
    const auto runningServer = server();
    if (!runningServer)
    {
        throw Exception("The server is stopped. Start it to use this operation.");
    }
    return *runningServer;
}

void ControlService::requireReachableRedis(const CInitialSetup& setup)
{
    if (!setup.m_persistence_mode.isNull() &&
        String(setup.m_persistence_mode.asString()).trim().toLowerCase() == "none")
    {
        return;
    }
    if (!setup.m_persistence_database_type.isNull() &&
        !String(setup.m_persistence_database_type.asString()).trim().empty() &&
        String(setup.m_persistence_database_type.asString()).trim().toLowerCase() != "redis")
    {
        return;
    }
    const auto redisHost = String(setup.m_redis_host.asString()).trim();
    if (redisHost.empty())
    {
        // No address means no persistence, which is a working configuration and nothing to check.
        return;
    }

    const auto redisPort = setup.m_redis_port.asInteger();
    constexpr auto highestPort = 65535;
    if (redisPort < 1 || redisPort > highestPort)
    {
        // Left to applyInitialSetup, which refuses it with the rest of the port checking. There
        // is nothing here to connect to in the meantime.
        return;
    }

    // Really connected to, not merely reached: RedisConnect speaks the protocol and comes back
    // with the server's own description, so something else listening on the port is caught too.
    //
    // Asked before anything is written. A setup naming a Redis that is not there produces a
    // broker which starts, quietly falls back to keeping everything in memory, and mentions it
    // only in the log - which is not where the person who just pressed Submit is looking.
    try
    {
        const String password = setup.m_redis_password.asString();
        String username = setup.m_redis_username.asString();
        if (!username.empty() && password.empty())
        {
            throw Exception("Enter a Redis password with the username, or leave both credentials empty.");
        }
        if (username.empty() && !password.empty()) username = "default";
        const auto database = setup.m_redis_database.asInteger();
        if (database < 0 || database > 15)
        {
            throw Exception("Choose a Redis database number between 0 and 15.");
        }
        RedisStorage::probeReachable(redisHost.c_str(), static_cast<uint16_t>(redisPort),
                                     username, password, database);
    }
    catch (const Exception& exception)
    {
        // The reason as it came, without a full stop of our own: SPTK's messages already end
        // with one, and two in a row is what the reader notices instead of the reason.
        throw Exception("Redis at " + redisHost + ":" + to_string(redisPort) + " cannot be reached: " +
                        String(exception.message()).trim() + " Correct the address, or leave it "
                        "empty to run without persistence.");
    }
}

void ControlService::requireReachableDatabase(const CInitialSetup& setup)
{
    const auto databaseUri = String(setup.m_database_uri.asString()).trim();
    if (databaseUri.empty())
    {
        // No URI means the default SQLite, which is always reachable and nothing to check.
        return;
    }

    // Really reached, for the same reason as Redis: a URI that does not answer now produces
    // a broker that cannot start, and the person who just pressed Submit is not reading the
    // log. Asked before anything is written, so a wrong address leaves the current configuration
    // as it was.
    try
    {
        auto pool = make_shared<DatabaseConnectionPool>(databaseUri, 1);
        {
            const AutoDatabaseConnection connection(*pool);
            Query probe(connection.connection(), "SELECT 1");
            probe.open();
            probe.close();
        }

        // A cluster's configuration lives in a PostgreSQL or MySQL database: SQLite is one
        // machine's file. Checked here rather than discovered at the next startup.
        {
            ClusterStore store(pool);
            if (!store.isClusterDatabase())
            {
                throw Exception("SQLite is one machine's file, and a cluster's configuration cannot "
                                "live in one. The accounts database must be a PostgreSQL or MySQL database.");
            }
        }

        // If the database already holds accounts from another node, the administrator password
        // must match: a wrong one would overwrite an account the cluster is already using, and
        // the person who just submitted it is the only one who can correct it.
        {
            UserStore users(pool);
            // A fresh database has no accounts table yet. Initialise the schema before looking
            // for an administrator; existing accounts are left untouched by createSchema().
            users.createSchema();
            if (!users.users().empty())
            {
                (void) users.checkSetupPasswords(setup.m_admin_password.asString(), setup.m_cluster_password.asString());
            }
        }
    }
    catch (const Exception&)
    {
        throw;
    }
    catch (const std::exception& e)
    {
        throw Exception("The accounts database at " + UriSecret::hidden(databaseUri) +
                        " cannot be reached: " + e.what() +
                        " Correct the URI, or leave it empty to keep the accounts on this machine.");
    }
}

bool ControlService::isUnconfiguredAdministrator(const String& username, const String& password) const
{
    return password.empty() && username == Settings::administratorUsername() &&
           !getSettings()->administratorPasswordSet();
}

void ControlService::prepareJwtState()
{
    if (const auto settings = getSettings(); settings && !settings->configurationPath().empty())
    {
        m_jwtManager.stateFile(settings->configurationPath().parent_path() / "xmq_jwt.state");
    }
}

void ControlService::authenticate(HttpAuthentication* authentication, CUser& user,
                                   std::set<std::string>& permissions)
{
    permissions.clear();
    prepareJwtState();
    if (authentication == nullptr || authentication->type() != HttpAuthentication::Type::BEARER)
    {
        throw sptk::HTTPException(401, "Not authenticated");
    }
    constexpr auto jwtOffset = 7;
    const String jwt = authentication->getHeader().substr(jwtOffset);
    if (!m_jwtManager.validateToken(jwt))
    {
        throw sptk::HTTPException(401, "Not authenticated or session expired");
    }

    const auto data = authentication->getData();
    const auto userData = data ? data->findFirst("user") : nullptr;
    if (userData == nullptr)
    {
        throw sptk::HTTPException(401, "Not authenticated: invalid JWT data");
    }
    const auto username = userData->getString("username");
    const auto password = userData->getString("password");

    std::string authSource = "local";
    Strings idpGroups;
    if (data)
    {
        const auto sessionNode = data->findFirst("session");
        if (sessionNode)
        {
            const auto sourceNode = sessionNode->findFirst("auth_source", xdoc::SearchMode::ImmediateChild);
            if (sourceNode && sourceNode->textValue())
            {
                authSource = std::string(*sourceNode->textValue());
            }
            const auto groupsNode = sessionNode->findFirst("groups", xdoc::SearchMode::ImmediateChild);
            if (groupsNode)
            {
                for (const auto& value: groupsNode->textValues())
                {
                    idpGroups.push_back(value);
                }
            }
        }
    }

    auto& users = getSettings()->userManager();
    user.m_username = username;

    if (authSource == "local")
    {
        if (isUnconfiguredAdministrator(username, password))
        {
            permissions = admin_permissions::all();
            return;
        }
        if (!users.authenticate(username, password))
        {
            throw sptk::HTTPException(401, "Not authenticated");
        }
        if (!users.findUser(username).m_is_enabled.asBool())
        {
            throw sptk::HTTPException(401, "User access is disabled");
        }
        permissions = users.permissionsOf(username);
        return;
    }

    // An identity-provider session was verified at sign-in and carries its mapped XMQ groups.
    // The local account still has to exist and be enabled, and permissions are resolved from the
    // current group definitions, so editing a role applies to live sessions at once.
    if (!users.hasUser(username) && users.store())
    {
        // Another node may have provisioned this IdP account; read it from the shared store before
        // refusing a session that its own node has just issued.
        try
        {
            users.refreshUser(username);
        }
        catch (const std::exception&)
        {
        }
    }
    if (!users.hasUser(username))
    {
        throw sptk::HTTPException(401, "Not authenticated");
    }
    if (!users.findUser(username).m_is_enabled.asBool())
    {
        throw sptk::HTTPException(401, "User access is disabled");
    }
    permissions = users.permissionsForGroups(idpGroups);
}

void ControlService::requirePermission(const CUser& user, const std::set<std::string>& permissions,
                                       const std::string& operation, const std::string_view permission,
                                       HttpAuthentication* authentication)
{
    if (permissions.contains(std::string(permission)))
    {
        return;
    }
    const std::string message = "Permission denied: missing '" + std::string(permission) + "' for " + operation;
    try
    {
        auditEvent(user.m_username, operation, "", authentication, false,
                   "missing permission: " + std::string(permission));
    }
    catch (const std::exception& auditError)
    {
        throw sptk::HTTPException(403, message + " (audit log: " + auditError.what() + ")");
    }
    throw sptk::HTTPException(403, message);
}

void ControlService::ClientControl(const CClientControl& input, CClientControlResponse& output,
                                   HttpAuthentication* authentication)
{
    try
    {
        std::set<std::string> permissions;
        CUser user;
        authenticate(authentication, user, permissions);
        requirePermission(user, permissions, "ClientControl",
                          admin_permissions::manage_sessions, authentication);

        const auto            action = input.m_action.asString();
        const std::string     actionName(action.c_str());
        ClientControlRequest request;
        request.clientId = input.m_client_id.asString().c_str();
        if (request.clientId.empty())
        {
            throw Exception("Client ID is required.");
        }

        if (actionName == "disconnect")
        {
            request.action = ClientAction::Disconnect;
            request.publishWill = !input.m_publish_will.isNull() && input.m_publish_will.asBool();
        }
        else if (actionName == "delete_session")
        {
            request.action = ClientAction::DeleteSession;
        }
        else if (actionName == "list_subscriptions")
        {
            request.action = ClientAction::ListSubscriptions;
        }
        else if (actionName == "subscribe")
        {
            request.action = ClientAction::Subscribe;
            if (input.m_topic.isNull() || input.m_topic.asString().empty())
            {
                throw Exception("A topic filter is required for subscribe.");
            }
            request.topic = input.m_topic.asString().c_str();
            request.qos = input.m_qos.isNull() ? 0 : static_cast<int>(input.m_qos.asInteger());
        }
        else if (actionName == "unsubscribe")
        {
            request.action = ClientAction::Unsubscribe;
            if (input.m_topic.isNull() || input.m_topic.asString().empty())
            {
                throw Exception("A topic filter is required for unsubscribe.");
            }
            request.topic = input.m_topic.asString().c_str();
        }
        else
        {
            throw Exception("Unknown client action: " + actionName);
        }

        const bool mutating = request.action != ClientAction::ListSubscriptions;
        if (mutating)
        {
            auditPrepare();
        }
        const auto result = requireServer().clientControl(request);
        if (mutating)
        {
            const std::string target = request.action == ClientAction::Subscribe ||
                                               request.action == ClientAction::Unsubscribe
                                           ? request.clientId + " " + request.topic
                                           : request.clientId;
            auditEvent(user.m_username, "client." + actionName, target, authentication,
                       result.success, result.error);
        }
        if (!result.success)
        {
            output.m_result.m_success = false;
            output.m_result.m_description = result.error.c_str();
            return;
        }
        for (const auto& description: result.subscriptions)
        {
            CSubscription subscription;
            subscription.m_topic = description.topic.c_str();
            subscription.m_qos = description.qos;
            subscription.m_options = description.options;
            output.m_subscription.push_back(std::move(subscription));
        }
        output.m_result.m_success = true;
    }
    catch (const sptk::HTTPException&) { throw; }
    catch (const Exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.message();
    }
    catch (const std::exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.what();
    }
}

void ControlService::GetClientSessions(const CGetClientSessions& input, CGetClientSessionsResponse& output, HttpAuthentication* authentication)
{
    try
    {
        std::set<std::string> permissions;
        CUser user;
        authenticate(authentication, user, permissions);
        requirePermission(user, permissions, "GetClientSessions",
                          admin_permissions::read_state, authentication);

        const std::string prefix = input.m_prefix.asString();
        const auto limit = input.m_limit.asInteger();
        if (prefix.size() > 256)
        {
            throw Exception("Client ID prefix is too long (maximum 256 characters).");
        }
        if (limit < 1 || limit > 500)
        {
            throw Exception("Session limit must be between 1 and 500.");
        }

        const auto sessions = requireServer().getClientSessionManager()->findSessions(prefix, limit);
        output.m_has_more = sessions.size() > static_cast<size_t>(limit);
        for (size_t index = 0; index < std::min(sessions.size(), static_cast<size_t>(limit)); ++index)
        {
            const auto& session = sessions[index];
            CClientSessionInfo info;
            info.m_client_id = session->getClientId();
            info.m_online = session->isConnected();
            info.m_persistent = !session->isCleanSession();
            info.m_subscription_count = static_cast<int>(std::min(session->subscriptionCount(), static_cast<size_t>(INT_MAX)));
            const auto queue = session->getInflightQueue();
            info.m_queued_messages = queue ? static_cast<int>(std::min(queue->size(), static_cast<size_t>(INT_MAX))) : 0;

            if (const auto connectedAt = session->connectedAt(); connectedAt != 0)
            {
                std::tm utc {};
#ifdef _WIN32
                gmtime_s(&utc, &connectedAt);
#else
                gmtime_r(&connectedAt, &utc);
#endif
                char timestamp[32] {};
                std::strftime(timestamp, sizeof(timestamp), "%Y-%m-%dT%H:%M:%SZ", &utc);
                info.m_connected_at = timestamp;
            }
            output.m_client_sessions.push_back(std::move(info));
        }
        output.m_result.m_success = true;
    }
    catch (const sptk::HTTPException&) { throw; }
    catch (const Exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.message();
    }
    catch (const std::exception& e)
    {
        // Backstop: anything thrown here that is not an sptk::Exception would otherwise escape
        // the handler and leave the caller waiting for a response that never comes, rather than
        // showing the reason.
        output.m_result.m_success = false;
        output.m_result.m_description = e.what();
    }
}

void ControlService::Login(const CLogin& input, CLoginResponse& output, HttpAuthentication* authentication)
{
    std::string username = input.m_username.asString();

    const auto recordFailure = [this, &output, &username, authentication](const Exception& original)
    {
        std::string description(original.message().c_str());
        try
        {
            auditEvent(username, "login", username, authentication, false, description);
        }
        catch (const std::exception& auditError)
        {
            description = auditError.what();
        }
        output.m_result.m_success = false;
        output.m_result.m_description = description.c_str();
        // A login that cannot be audited is refused rather than granting a session, and a login
        // the server refuses is a refusal the client reads from the status, not from a body it
        // might not parse - so it is here, as an HTTP 401, rather than as a 200 carrying
        // result.success = false.
        throw sptk::HTTPException(401, description);
    };
    const auto recordStandardFailure = [this, &output, &username, authentication](const std::exception& original)
    {
        std::string description(original.what());
        try
        {
            auditEvent(username, "login", username, authentication, false, description);
        }
        catch (const std::exception& auditError)
        {
            description = auditError.what();
        }
        output.m_result.m_success = false;
        output.m_result.m_description = description.c_str();
        throw sptk::HTTPException(401, description);
    };

    try
    {
        prepareJwtState();
        const auto settings = getSettings();
        const auto configuration = settings->managementAuth();
        const auto mode = ManagementAuth::mode(configuration);
        auto& users = settings->userManager();
        const auto password = input.m_password.asString();

        std::string sessionPassword;
        std::set<std::string> permissions;
        Strings effectiveGroups;
        std::string auditDetail;

        if (mode == "local")
        {
            const bool unconfiguredAdministrator = isUnconfiguredAdministrator(username, password);
            if (!unconfiguredAdministrator && !users.authenticate(username, password))
            {
                throw Exception("Invalid username or password");
            }
            const auto stored = users.findUser(username);
            if (!stored.m_is_enabled.asBool())
            {
                throw Exception("User access is disabled");
            }
            sessionPassword = password;
            permissions = unconfiguredAdministrator ? admin_permissions::all() : users.permissionsOf(username);
        }
        else
        {
            ManagementIdentity identity;
            if (mode == "jwt")
            {
                identity = ManagementAuth::authenticateJwt(configuration, authentication, username, password);
            }
            else if (mode == "ldap")
            {
                identity = ManagementAuth::authenticateLdap(configuration, username, password);
            }
            else
            {
                throw Exception("Unknown management authentication mode: " + mode);
            }

            username = identity.username;
            if (!users.hasUser(username) && users.store())
            {
                try
                {
                    users.refreshUser(username);
                }
                catch (const std::exception&)
                {
                }
            }
            if (!users.hasUser(username))
            {
                // An IdP-provisioned account has no local password, so it cannot sign in through
                // the local path until an administrator explicitly gives it one.
                CUser provisioned;
                provisioned.m_username = username;
                provisioned.m_password = "";
                provisioned.m_is_enabled = true;
                users.addUser(provisioned);
                if (const auto runningServer = server())
                {
                    runningServer->accountsChanged();
                    if (const auto cluster = runningServer->cluster())
                    {
                        cluster->notifyAccountsChanged();
                    }
                }
            }
            const auto stored = users.findUser(username);
            if (!stored.m_is_enabled.asBool())
            {
                throw Exception("User access is disabled");
            }

            const auto mappingText = configuration.m_group_mappings.isNull()
                                         ? std::string()
                                         : std::string(configuration.m_group_mappings.asString().c_str());
            const bool mappingConfigured = mappingText.find_first_not_of(" \t\r\n") != std::string::npos;
            for (const auto& group: identity.groups)
            {
                if (users.hasGroup(group))
                {
                    effectiveGroups.push_back(String(group.c_str()));
                }
                else if (mappingConfigured)
                {
                    throw Exception("Mapped XMQ group doesn't exist: " + group);
                }
            }
            permissions = users.permissionsForGroups(effectiveGroups);
            auditDetail = "source=" + identity.source + " groups=" + joinStrings(effectiveGroups);
        }

        CUser tempUser;
        tempUser.m_username = username;
        tempUser.m_password = sessionPassword;
        const auto token = m_jwtManager.generateToken(tempUser, mode == "local" ? "local" : mode,
                                                       effectiveGroups);

        // Written before the token is handed out: a login that cannot be audited is refused rather
        // than granting a session that leaves no record.
        auditEvent(username, "login", username, authentication, true, auditDetail);

        output.m_token = token;

        // The permission set, so the interface can decide which controls to show.
        for (const auto& permission: permissions)
        {
            output.m_permissions.push_back(sptk::WSString(permission.c_str()));
        }

        // Told at sign-in rather than left for a page to discover: it is what decides where the
        // browser goes next, and a server nobody has set up has one thing to do before anything
        // else on it means much.
        output.m_setup_required = !settings->administratorPasswordSet();
        output.m_result.m_success = true;
    }
    catch (const sptk::HTTPException&) { throw; }
    catch (const Exception& e)
    {
        recordFailure(e);
    }
    catch (const std::exception& e)
    {
        // Backstop: anything thrown here that is not an sptk::Exception would otherwise escape
        // the handler and leave the caller waiting for a response that never comes, rather than
        // showing the reason.
        recordStandardFailure(e);
    }
}

void ControlService::AuditControl(const CAuditControl& input, CAuditControlResponse& output,
                                  HttpAuthentication* authentication)
{
    try
    {
        std::set<std::string> permissions;
        CUser user;
        authenticate(authentication, user, permissions);
        requirePermission(user, permissions, "AuditControl",
                          admin_permissions::edit_security, authentication);

        const auto settings = getSettings();
        const auto action = input.m_action.asString();
        if (action == "get")
        {
            output.m_settings = settings->auditSettings();
            output.m_result.m_success = true;
            return;
        }
        if (action != "set")
        {
            throw Exception("Unknown audit action: " + action);
        }
        if (input.m_settings.isNull())
        {
            throw Exception("Audit settings are required.");
        }

        if (m_controller && m_controller->isMqttPaused())
        {
            throw Exception("MQTT is paused; resume MQTT before changing the configuration.");
        }
        const auto previous = settings->auditSettings();
        const bool previousEnabled = previous.m_enabled.isNull() || previous.m_enabled.asBool();
        settings->setAuditSettings(input.m_settings);

        try
        {
            if (settings->auditEnabled())
            {
                m_auditLog.prepare(settings->auditFilePath(), settings->auditKeepDays());
            }
        }
        catch (...)
        {
            settings->setAuditSettings(previous);
            if (previousEnabled)
            {
                try
                {
                    m_auditLog.prepare(settings->auditFilePath(), settings->auditKeepDays());
                }
                catch (...)
                {
                }
            }
            throw;
        }

        const auto applied = settings->auditSettings();
        const std::string appliedPath(applied.m_path.asString().c_str());
        const std::string target = std::string("enabled=") +
                                   ((applied.m_enabled.isNull() || applied.m_enabled.asBool()) ? "true" : "false") +
                                   ",path=" + appliedPath +
                                   ",keep_days=" + std::to_string(applied.m_keep_days.asInteger());
        try
        {
            if (applied.m_enabled.isNull() || applied.m_enabled.asBool())
            {
                auditEvent(user.m_username, "audit.set", target, authentication, true);
            }
            else if (previousEnabled)
            {
                const auto oldPath = Settings::resolveAuditPath(std::string(previous.m_path.asString().c_str()));
                const auto node = std::string(settings->m_cluster.m_this_node.m_node_name.asString().c_str());
                const auto nodeAddress = std::string(settings->m_cluster.m_this_node.m_host_port.asString().c_str());
                m_auditLog.write(oldPath, static_cast<int>(previous.m_keep_days.asInteger()),
                                 std::string(user.m_username.asString().c_str()), "audit.set", target, true, "",
                                 node, nodeAddress, "control-api", auditSourceAddress(authentication));
            }
        }
        catch (...)
        {
            settings->setAuditSettings(previous);
            try
            {
                if (previousEnabled)
                {
                    m_auditLog.prepare(settings->auditFilePath(), settings->auditKeepDays());
                }
                else
                {
                    m_auditLog.close();
                }
            }
            catch (...)
            {
            }
            throw;
        }

        output.m_settings = applied;
        output.m_result.m_success = true;
    }
    catch (const sptk::HTTPException&) { throw; }
    catch (const Exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.message();
    }
    catch (const std::exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.what();
    }
}

void ControlService::auditPrepare(const bool allowWhilePaused)
{
    if (!allowWhilePaused && m_controller && m_controller->isMqttPaused())
    {
        throw Exception("MQTT is paused; resume MQTT before changing the configuration.");
    }
    const auto settings = getSettings();
    if (!settings || !settings->auditEnabled())
    {
        return;
    }
    m_auditLog.prepare(settings->auditFilePath(), settings->auditKeepDays());
}

void ControlService::auditEvent(const sptk::String& user, const std::string& operation,
                                const std::string& target, const HttpAuthentication* authentication,
                                const bool success, const std::string& detail)
{
    const auto settings = getSettings();
    if (!settings || !settings->auditEnabled())
    {
        return;
    }
    const auto node = std::string(settings->m_cluster.m_this_node.m_node_name.asString().c_str());
    const auto nodeAddress = std::string(settings->m_cluster.m_this_node.m_host_port.asString().c_str());
    m_auditLog.write(settings->auditFilePath(), settings->auditKeepDays(),
                     std::string(user.c_str()), operation, target, success, detail,
                     node, nodeAddress, "control-api", auditSourceAddress(authentication));
}

void ControlService::LoggingControl(const CLoggingControl& input, CLoggingControlResponse& output, HttpAuthentication* authentication)
{
    try
    {
        std::set<std::string> permissions;
        CUser user;
        authenticate(authentication, user, permissions);
        requirePermission(user, permissions, "LoggingControl",
                          admin_permissions::edit_config, authentication);

        const auto settings = getSettings();

        CLogging currentLogging;
        settings->loggingControl("get", currentLogging);

        if (input.m_action.asString() == "set")
        {
            auditPrepare();
            CLogging logging(input.m_logging);
            settings->loggingControl(input.m_action, logging);
            try
            {
                if (const auto runningServer = server())
                {
                    runningServer->loggerReset();
                }
            }
            catch (const std::exception& e)
            {
                throw Exception(e.what());
            }
            catch (...)
            {
                throw Exception("Unknown error while resetting logger");
            }
            auditEvent(user.m_username, "logging.set", "logging", authentication);
        }
        else if (input.m_action.asString() == "get")
        {
            output.m_logging = currentLogging;
        }
        output.m_result.m_success = true;
    }
    catch (const sptk::HTTPException&) { throw; }
    catch (const Exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.message();
    }
    catch (const std::exception& e)
    {
        // Backstop: anything thrown here that is not an sptk::Exception would otherwise escape
        // the handler and leave the caller waiting for a response that never comes, rather than
        // showing the reason.
        output.m_result.m_success = false;
        output.m_result.m_description = e.what();
    }
}

void ControlService::GetSubscriptions(const CGetSubscriptions&, CGetSubscriptionsResponse& output, HttpAuthentication* authentication)
{
    try
    {
        std::set<std::string> permissions;
        CUser user;
        authenticate(authentication, user, permissions);
        requirePermission(user, permissions, "GetSubscriptions",
                          admin_permissions::read_state, authentication);

        if (const auto runningServer = server())
        {
            for (auto        filteredSubscriptions = runningServer->getSubscriptionManager()->getSubscriptions("#");
                 const auto& topic: views::keys(filteredSubscriptions))
            {
                CSubscription subscription;
                subscription.m_topic = topic->fullName();
                output.m_subscription.push_back(subscription);
            }
        }
        output.m_result.m_success = true;
    }
    catch (const sptk::HTTPException&) { throw; }
    catch (const Exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.message();
    }
    catch (const std::exception& e)
    {
        // Backstop: anything thrown here that is not an sptk::Exception would otherwise escape
        // the handler and leave the caller waiting for a response that never comes, rather than
        // showing the reason.
        output.m_result.m_success = false;
        output.m_result.m_description = e.what();
    }
}

namespace
{
/// The operations that check a permission before doing anything.
///
/// The set is a statement about the API surface, not something derived from the code: it is what
/// the OpenAPI document promises that a caller is refused with 403, and the tests assert the
/// document against it. Every operation except Login and SetupState is one of these. The test
/// compares the document against a hard-coded list, so a drift between this set and
/// requirePermission()'s call sites is not automatically detected - it is caught only when the
/// set is edited to match the code.
const std::set<std::string>& permissionCheckedOperations()
{
    static const std::set<std::string> operations {
        "AlertControl", "AuditControl", "BehaviourPolicyControl", "BridgeControl", "ClientControl", "ClusterControl",
        "CountState", "ExtensionControl", "ExportUsers", "GetAlerts", "GetBackupArchive",
        "GetBackupDefaults", "GetClientSessions", "GetDiagnosticArchive", "GetMetricsHistory",
        "GetStatistics", "GetSubscriptions", "GetTemplateArchive", "HistoryControl",
        "InitialSetupControl", "ListenerControl", "LimitsControl", "LoggingControl",
        "MosquittoImportControl", "MqttAddonsControl", "OtlpControl", "PermissionsControl", "PersistenceControl",
        "PrometheusControl", "RestoreBackup", "SchemaPolicyControl", "ServerControl",
        "SparkplugControl", "TransformationPolicyControl",
        "ServiceControl", "SettingsControl", "SSLKeysControl", "TraceControl", "UserControl",
        "UserGroupControl"
    };
    return operations;
}
} // namespace

void ControlService::handleError(const xdoc::SNode& /*xmlContent*/, const xdoc::SNode& /*jsonContent*/,
                                 const String& error, const int errorCode) const
{
    // The base implementation writes an error_code/error_description body and answers 200 - a
    // refusal the interface has to parse the body to notice. Here the status is the verdict: a
    // real status is carried by the exception that reached this method, an unknown operation is a
    // 404, and anything else is a 500.
    if (errorCode != 0)
    {
        throw sptk::HTTPException(static_cast<size_t>(errorCode), error);
    }
    const auto unknownOperation = error.starts_with("Request '") &&
                                  error.ends_with("' is not defined in this service");
    if (unknownOperation)
    {
        throw sptk::HTTPException(404, error);
    }
    throw sptk::HTTPException(500, error);
}

String ControlService::openapi() const
{
    // The generated document describes the service as wsdl2cxx sees it: paths, schemas and
    // request bodies, plus hard-coded 200/401/404/500 responses and two security schemes. It is
    // post-processed here so the document says what the API actually does: the per-operation
    // responses a client can see, the shared Error schema behind every fault, and the two
    // authentication scenarios - no security for Login and SetupState, bearerAuth for the rest.
    const auto generated = CXmqServiceBase::openapi();

    xdoc::Document document;
    document.root()->load(xdoc::DataFormat::JSON, generated);

    const auto components = document.root()->findFirst("components");
    const auto schemas = components ? components->findFirst("schemas", xdoc::SearchMode::ImmediateChild) : nullptr;
    const auto securitySchemes = components ? components->findFirst("securitySchemes", xdoc::SearchMode::ImmediateChild) : nullptr;
    if (securitySchemes)
    {
        // Accounts take their credentials in the Login body now, not in HTTP basic auth.
        securitySchemes->remove("basicAuth");
    }

    // The shared fault object, carried by every 4xx/5xx response.
    if (schemas && !schemas->findFirst("Error", xdoc::SearchMode::ImmediateChild))
    {
        const auto& errorSchema = schemas->pushNode("Error", xdoc::Node::Type::Object);
        errorSchema->set("type", "object");
        const auto& properties = errorSchema->pushNode("properties", xdoc::Node::Type::Object);
        auto errorProperty = properties->pushNode("error", xdoc::Node::Type::Object);
        errorProperty->set("type", "string");
        auto statusCode = properties->pushNode("status_code", xdoc::Node::Type::Object);
        statusCode->set("type", "integer");
        statusCode->set("format", "int32");
        auto statusText = properties->pushNode("status_text", xdoc::Node::Type::Object);
        statusText->set("type", "string");
        const auto& required = errorSchema->pushNode("required", xdoc::Node::Type::Array);
        for (const auto& name: {"error", "status_code", "status_text"})
        {
            const auto& element = required->pushNode("", xdoc::Node::Type::Text);
            element->set(name);
        }
    }

    const auto paths = document.root()->findFirst("paths");
    for (const auto& pathNode: paths->nodes())
    {
        const auto operation = pathNode->findFirst("post", xdoc::SearchMode::ImmediateChild);
        if (!operation)
        {
            continue;
        }
        const auto operationName = operation->findFirst("operationId", xdoc::SearchMode::ImmediateChild)->getString();

        // Security: every operation but the two unauthenticated ones takes a bearer token. The
        // generated document already names bearerAuth for them, so only the two exceptions need
        // the security node removed.
        const bool unauthenticated = operationName == "Login" || operationName == "SetupState";
        if (unauthenticated)
        {
            operation->remove("security");
        }

        // Responses: 200 keeps the operation's own schema; every fault carries Error.
        const auto responses = operation->findFirst("responses", xdoc::SearchMode::ImmediateChild);
        const auto okSchemaRef = responses->findFirst("200", xdoc::SearchMode::ImmediateChild)
                                             ->findFirst("content", xdoc::SearchMode::ImmediateChild)
                                             ->findFirst("application/json", xdoc::SearchMode::ImmediateChild)
                                             ->findFirst("schema", xdoc::SearchMode::ImmediateChild)
                                             ->getString("$ref");
        responses->clearChildren();
        const auto addResponse = [responses](const String& code, const String& description, const String& ref)
        {
            const auto& response = responses->pushNode(code, xdoc::Node::Type::Object);
            response->set("description", description);
            const auto& content = response->pushNode("content", xdoc::Node::Type::Object);
            const auto& appJson = content->pushNode("application/json", xdoc::Node::Type::Object);
            const auto& schema = appJson->pushNode("schema", xdoc::Node::Type::Object);
            schema->set("$ref", ref);
        };

        addResponse("200", "Ok", okSchemaRef);
        addResponse("400", "Bad request", "#/components/schemas/Error");
        if (operationName == "Login" || !unauthenticated)
        {
            addResponse("401", "Unauthorized", "#/components/schemas/Error");
        }
        if (permissionCheckedOperations().contains(operationName))
        {
            addResponse("403", "Forbidden", "#/components/schemas/Error");
        }
        addResponse("404", "Not found", "#/components/schemas/Error");
        addResponse("406", "Not acceptable", "#/components/schemas/Error");
        addResponse("500", "Server error", "#/components/schemas/Error");
    }

    Buffer output;
    document.exportTo(xdoc::DataFormat::JSON, output, true);
    return {output.c_str(), output.bytes()};
}

void ControlService::SetupState(const CSetupState& /*input*/, CSetupStateResponse& output,
                                HttpAuthentication* /*authentication*/)
{
    // No authenticate() call, and that is the point: this is asked before anyone has signed in,
    // by a page deciding whether to offer a sign-in form at all. On a server that has never been
    // set up there is nobody to sign in as - the administrator has no password - so offering the
    // form means explaining an empty password to whoever installed it.
    try
    {
        output.m_setup_required = !getSettings()->administratorPasswordSet();
        output.m_result.m_success = true;
    }
    catch (const std::exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.what();
    }
}

namespace {

/// The declared type, as a name the interface can switch on. A secret is named so that the screen
/// masks it and never puts it in a field that a browser might remember.
const char* settingTypeName(const xmq_setting_type type)
{
    switch (type)
    {
        case XMQ_SETTING_INTEGER:
            return "integer";
        case XMQ_SETTING_BOOLEAN:
            return "boolean";
        case XMQ_SETTING_CHOICE:
            return "choice";
        case XMQ_SETTING_SECRET:
            return "secret";
        case XMQ_SETTING_LIST:
            return "list";
        case XMQ_SETTING_STRING:
            break;
    }
    return "string";
}

void describeInto(const ExtensionHost::Description& from, CExtension& into)
{
    into.m_name = from.m_name;
    into.m_extension_instance = from.m_extensionInstance;
    into.m_page = from.m_page;
    into.m_group = from.m_group;
    into.m_extension_enabled = from.m_extensionEnabled;
    into.m_configuration_enabled = from.m_configurationEnabled;
    into.m_display_name = from.m_displayName;
    into.m_version = from.m_version;
    into.m_description = from.m_description;
    into.m_library = from.m_library.string();
    into.m_source = from.m_source.string();
    into.m_ui_definition = from.m_uiDefinition;
    into.m_ui_error = from.m_uiError;
    into.m_running = from.m_running;
    into.m_required = from.m_required;
    into.m_observer = (from.m_capabilities & XMQ_CAP_OBSERVER) != 0;
    into.m_authenticator = (from.m_capabilities & XMQ_CAP_AUTHENTICATOR) != 0;
    into.m_authorizer = (from.m_capabilities & XMQ_CAP_AUTHORIZER) != 0;
    into.m_message_tap = (from.m_capabilities & XMQ_CAP_MESSAGE_TAP) != 0;
    into.m_log_tap = (from.m_capabilities & XMQ_CAP_LOG_TAP) != 0;
    into.m_sink = (from.m_capabilities & XMQ_CAP_SINK) != 0;
    into.m_events_delivered = static_cast<int>(from.m_eventsDelivered);
    into.m_admitted = static_cast<int>(from.m_admitted);
    into.m_refused = static_cast<int>(from.m_refused);
    into.m_store_errors = static_cast<int>(from.m_storeErrors);
    into.m_messages_delivered = static_cast<int>(from.m_messagesDelivered);
    into.m_messages_dropped = static_cast<int>(from.m_messagesDropped);
    into.m_logs_delivered = static_cast<int>(from.m_logsDelivered);
    into.m_logs_dropped = static_cast<int>(from.m_logsDropped);
    into.m_schema_rejected = static_cast<int>(std::min<uint64_t>(from.m_exportOutcomes[XMQ_EXPORT_SCHEMA_REJECTED], INT_MAX));
    into.m_sink_failures = static_cast<int>(std::min<uint64_t>(from.m_exportOutcomes[XMQ_EXPORT_SINK_FAILED], INT_MAX));
    into.m_queue_failures = static_cast<int>(std::min<uint64_t>(from.m_exportOutcomes[XMQ_EXPORT_QUEUE_FAILED], INT_MAX));
    into.m_dead_letter_accepted = static_cast<int>(std::min<uint64_t>(from.m_exportOutcomes[XMQ_EXPORT_DEAD_LETTER_ACCEPTED], INT_MAX));
    into.m_dead_letter_failures = static_cast<int>(std::min<uint64_t>(from.m_exportOutcomes[XMQ_EXPORT_DEAD_LETTER_FAILED], INT_MAX));
    into.m_last_schema_path = from.m_lastSchemaPath;
    into.m_last_schema_keyword = from.m_lastSchemaKeyword;

    for (const auto& setting: from.m_settings)
    {
        CExtensionSetting described;
        described.m_name = setting.m_name;
        described.m_label = setting.m_label;
        described.m_description = setting.m_description;
        described.m_type = settingTypeName(setting.m_type);
        described.m_default_value = setting.m_defaultValue;
        described.m_choices = setting.m_choices;
        described.m_pattern = setting.m_pattern;
        described.m_required = setting.m_required;
        described.m_declared = setting.m_declared;

        // A secret never leaves the broker. The screen shows that one is set, not what it is - a
        // connection URI with a password in it is the ordinary case, and a value that reaches the
        // browser reaches screenshots and bug reports with it.
        described.m_value = setting.m_type == XMQ_SETTING_SECRET
                                ? String(setting.m_value.empty() ? "" : string(ExtensionHost::secretMask))
                                : String(setting.m_value);

        into.m_settings.push_back(described);
    }

    // A preset is a form-filling suggestion, not a configuration: it carries only names and values
    // of settings the extension declares, and never a secret - the extension is responsible for
    // that, and a preset that set one would have to hold it here.
    for (const auto& preset: from.m_presets)
    {
        CExtensionPreset described;
        described.m_name = preset.m_name;
        described.m_label = preset.m_label;
        described.m_description = preset.m_description;
        described.m_choice_setting = preset.m_choiceSetting;
        described.m_choice_value = preset.m_choiceValue;
        for (const auto& [name, value]: preset.m_values)
        {
            CExtensionSettingValue one;
            one.m_name = name;
            one.m_value = value;
            described.m_settings.push_back(one);
        }
        into.m_presets.push_back(described);
    }
}

} // namespace

void ControlService::ExtensionControl(const CExtensionControl& input, CExtensionControlResponse& output,
                                      HttpAuthentication* authentication)
{
    try
    {
        ExtensionHost::Report report;

        std::set<std::string> permissions;
        CUser caller;
        authenticate(authentication, caller, permissions);
        requirePermission(caller, permissions, "ExtensionControl",
                          admin_permissions::manage_extensions, authentication);

        const auto action = input.m_action.asString();
        const bool mutating = action == "enable" || action == "disable" ||
                              action == "add_instance" || action == "enable_extension" ||
                              action == "disable_extension" || action == "set_configuration_enabled" ||
                              action == "rename_instance" || action == "remove_instance" || action == "set";
        if (mutating)
        {
            auditPrepare();
        }
        std::string auditTarget(input.m_name.asString().c_str());
        if (!input.m_extension_instance.isNull() && !input.m_extension_instance.asString().empty())
        {
            auditTarget += "/" + std::string(input.m_extension_instance.asString().c_str());
        }

        if (action == "enable" || action == "disable")
        {
            const auto name = ExtensionHost::identityOf(input.m_name.asString(),
                                                        input.m_extension_instance.asString());
            if (name.empty())
            {
                throw Exception("Which extension? The action needs a name");
            }
            report = m_controller->switchExtension(name.c_str(), action == "enable");
        }
        else if (action == "test_sql")
        {
            using namespace xmq::webhook_sql;
            map<string, string> fields;
            for (const auto& item: input.m_settings)
                fields[item.m_name.asString()] = item.m_value.asString();
            SqlRow row;
            const auto source = fields["source"];
            if (source != "mqtt" && source != "logs")
                throw Exception("Expected MQTT or log test input.");
            row.log = source == "logs";
            row.timestamp = fields["timestamp"];
            if (row.log)
            {
                row.level = fields["level"];
                row.subject = fields["subject"];
                row.message = fields["message"];
                if (row.message.size() > 1048576)
                    throw Exception("Test log body exceeds 1 MiB.");
            }
            else
            {
                row.topic = fields["topic"];
                row.clientId = fields["client_id"];
                row.username = fields["username"];
                row.payload = fields["payload"];
                const auto& qos = fields["qos"];
                if (qos != "0" && qos != "1" && qos != "2")
                    throw Exception("QoS must be 0, 1 or 2.");
                row.qos = qos.front() - '0';
                const auto& retain = fields["retain"];
                if (retain != "true" && retain != "false")
                    throw Exception("Retain must be true or false.");
                row.retain = retain == "true";
                if (row.topic.empty() || row.topic.size() > 65535 ||
                    row.topic.find_first_of("+#") != string::npos || row.topic.find('\0') != string::npos)
                    throw Exception("Enter a valid MQTT topic name, not a filter.");
                if (row.payload.size() > 1048576)
                    throw Exception("Test payload exceeds 1 MiB.");
            }
            // The draft is parsed here before any test input is evaluated, so the two ways to
            // reach this call - Test rule and Apply's preflight - report the same syntax errors.
            auto rules = sqlRules(trimmed(fields["sql"]), row.log);
            const auto match = evaluateSql(rules, row);
            output.m_message = "{\"matched\":" + string(match.body ? "true" : "false") +
                ",\"rule\":" + to_string(match.rule) +
                ",\"invalid_json\":" + (match.invalidJson ? "true" : "false") +
                ",\"fields\":" + match.body.value_or("null") + "}";
            output.m_result.m_success = true;
            return;
        }
        else if (action == "add_instance")
        {
            const auto name = input.m_name.asString();
            const auto instance = input.m_extension_instance.asString();
            const auto displayName = input.m_display_name.asString();
            if (name.empty() || instance.empty() || displayName.empty())
            {
                throw Exception("Which data integration? The action needs a type and a name");
            }
            report = m_controller->addExtensionInstance(name, instance, displayName);
        }
        else if (action == "enable_extension" || action == "disable_extension")
        {
            const auto name = input.m_name.asString();
            if (name.empty())
            {
                throw Exception("Which extension? The action needs a name");
            }
            report = m_controller->switchExtensionEnabled(name, action == "enable_extension");
        }
        else if (action == "set_configuration_enabled")
        {
            const auto name = input.m_name.asString();
            if (name.empty())
            {
                throw Exception("Which data integration? The action needs an extension name");
            }
            const auto identity = ExtensionHost::identityOf(name, input.m_extension_instance.asString());
            report = m_controller->setConfigurationEnabled(identity, input.m_enabled.asBool());
        }
        else if (action == "rename_instance" || action == "remove_instance")
        {
            const auto name = input.m_name.asString();
            const auto instance = input.m_extension_instance.asString();
            if (name.empty() || instance.empty())
            {
                throw Exception("Which data integration? The action needs a type and an instance");
            }
            if (action == "rename_instance")
            {
                const auto displayName = input.m_display_name.asString();
                if (displayName.empty())
                {
                    throw Exception("Enter a name for the data integration");
                }
                report = m_controller->renameExtensionInstance(name, instance, displayName);
            }
            else
            {
                report = m_controller->removeExtensionInstance(name, instance);
            }
        }
        else if (action == "set")
        {
            const auto name = ExtensionHost::identityOf(input.m_name.asString(),
                                                        input.m_extension_instance.asString());
            if (name.empty())
            {
                throw Exception("Which extension? The action needs a name");
            }

            // Reject a malformed rule before the controller writes settings to disk. The webhook
            // extension validates its own rules when it starts, but by then Apply has reported
            // success and the operator has a configuration file the broker cannot use. Use the
            // same parser as Test rule, with the same error text.
            using namespace xmq::webhook_sql;
            for (const auto& setting: input.m_settings)
            {
                const auto key = setting.m_name.asString();
                if (key != "sql_rule" && key != "log_sql_rule")
                    continue;
                const auto value = trimmed(setting.m_value.asString());
                if (!value.empty())
                    sqlRules(value, key == "log_sql_rule");
            }

            map<string, string> settings;
            for (const auto& setting: input.m_settings)
            {
                if (const auto key = setting.m_name.asString(); !key.empty())
                {
                    settings[key.c_str()] = setting.m_value.asString().c_str();
                }
            }
            report = m_controller->setExtensionSettings(name.c_str(), settings);
        }
        else if (action != "list" && action != "test_sql")
        {
            throw Exception("Unknown action: " + action);
        }

        // Listed after acting, so the answer shows the state the action left behind rather than the
        // one it found.
        for (const auto& described: m_controller->describeExtensions())
        {
            CExtension one;
            describeInto(described, one);
            output.m_list.push_back(one);
        }

        // An action that refused is not a success with an explanation attached: it goes back as a
        // failure, so the screen shows it the way it shows every other failure. The list above is
        // still sent, because what the operator most needs after a refusal is the state as it now
        // stands - which is the state the refusal preserved.
        if (report.failed())
        {
            if (mutating)
            {
                auditEvent(caller.m_username, "extension." + std::string(action.c_str()), auditTarget, authentication, false);
            }
            output.m_result.m_success = false;
            output.m_result.m_description = report.m_problems.join("\n");
            return;
        }

        output.m_message = report.m_notes.empty() ? String("Changes are accepted")
                                                  : report.m_notes.join("\n");
        if (mutating)
        {
            auditEvent(caller.m_username, "extension." + std::string(action.c_str()), auditTarget, authentication);
        }
        output.m_result.m_success = true;
    }
    catch (const sptk::HTTPException&) { throw; }
    catch (const Exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.message();
    }
    catch (const std::exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.what();
    }
}

void ControlService::SchemaPolicyControl(const CSchemaPolicyControl& input, CSchemaPolicyControlResponse& output,
                                         sptk::HttpAuthentication* authentication)
{
    try
    {
        std::set<std::string> permissions;
        CUser caller;
        authenticate(authentication, caller, permissions);
        requirePermission(caller, permissions, "SchemaPolicyControl", admin_permissions::edit_config, authentication);

        const auto action = input.m_action.asString();
        const bool mutating = action == "create" || action == "update" ||
                              action == "delete" || action == "set_enabled";
        if (mutating)
        {
            auditPrepare();
        }

        const auto settings = getSettings();
        if (!settings)
        {
            throw Exception("Settings are not loaded");
        }
        const auto pool = settings->accountsPool();
        if (!pool)
        {
            throw Exception("Managed schema policies need a configuration database");
        }

        SchemaPolicyStore store(pool);
        store.createSchema();

        const auto name = input.m_name.asString();
        const auto id = input.m_id.asInt64();
        std::string auditTarget = name.empty() ? (id > 0 ? "id " + std::to_string(id) : "") : std::string(name.c_str());

        // Compiles the whole prospective policy set the way the broker will load it, so a bad
        // policy is refused before anything is written: a saved row that fails to compile would
        // make every later reload fail.
        const auto validateProspective = [](const std::vector<SchemaPolicyStore::Row>& prospective)
        {
            // Disabled rows are compiled too: a policy saved broken would only surface when
            // somebody enables it, and that is not a reload an operator asks for believing it
            // may fail.
            std::vector<PublishSchemaPolicies::RuleInput> inputs;
            for (const auto& row: prospective)
            {
                inputs.push_back({row.m_name, row.m_topicFilter, row.m_schemaJson,
                                  SchemaPolicyStore::actionName(row.m_action), row.m_redirectTopic,
                                  row.m_userProperties});
            }
            try
            {
                (void)PublishSchemaPolicies::fromInputs(inputs);
            }
            catch (const std::exception& error)
            {
                throw Exception(std::string("The policy is not usable: ") + error.what());
            }
        };

        std::vector<SchemaPolicyStore::Row> responseRows;

        if (action == "list")
        {
            // below
        }
        else if (action == "get")
        {
            std::optional<SchemaPolicyStore::Row> found;
            if (id > 0)
            {
                found = store.find(id);
            }
            else if (!name.empty())
            {
                for (const auto& row: store.list())
                {
                    if (row.m_name == std::string(name.c_str()))
                    {
                        found = row;
                        break;
                    }
                }
            }
            else
            {
                throw Exception("A get needs the policy id or name");
            }
            if (!found.has_value())
            {
                throw Exception(id > 0 ? "No schema policy with id " + std::to_string(id)
                                       : "No schema policy named '" + std::string(name.c_str()) + "'");
            }
            responseRows.push_back(*found);
        }
        else if (action == "create")
        {
            const auto topicFilter = input.m_topic_filter.asString();
            const auto schemaJson = input.m_schema_json.asString();
            const auto policyAction = input.m_policy_action.asString();
            const auto redirectTopic = input.m_redirect_topic.asString();
            const auto userProperties = input.m_user_properties.asString();
            if (name.empty())
            {
                throw Exception("A schema policy needs a name");
            }
            if (topicFilter.empty())
            {
                throw Exception("A schema policy needs a topic filter");
            }
            if (schemaJson.empty())
            {
                throw Exception("A schema policy needs a JSON Schema");
            }
            if (!policyAction.empty() && policyAction != "reject" && policyAction != "redirect" &&
                policyAction != "drop" && policyAction != "disconnect")
            {
                throw Exception("Unknown policy action '" + std::string(policyAction.c_str()) + "': expected reject, redirect, drop or disconnect");
            }
            const auto actionEnum = SchemaPolicyStore::actionFromName(policyAction.empty() ? "reject" : std::string(policyAction.c_str()));
            if (actionEnum == SchemaPolicyStore::Action::Redirect && redirectTopic.empty())
            {
                throw Exception("A redirect policy needs a redirect topic");
            }
            if (actionEnum != SchemaPolicyStore::Action::Redirect && !userProperties.empty())
            {
                throw Exception("User properties are only supported with the redirect action");
            }

            SchemaPolicyStore::Row row;
            row.m_name = std::string(name.c_str());
            row.m_enabled = !input.m_enabled.isNull() ? input.m_enabled.asBool() : true;
            row.m_topicFilter = std::string(topicFilter.c_str());
            row.m_schemaJson = std::string(schemaJson.c_str());
            row.m_action = actionEnum;
            row.m_redirectTopic = actionEnum == SchemaPolicyStore::Action::Redirect ? std::string(redirectTopic.c_str()) : "";
            row.m_userProperties = actionEnum == SchemaPolicyStore::Action::Redirect ? std::string(userProperties.c_str()) : "";

            auto prospective = store.list();
            prospective.push_back(row);
            validateProspective(prospective);

            store.insert(row);
            auditTarget = row.m_name;
        }
        else if (action == "update")
        {
            if (id <= 0)
            {
                throw Exception("An update needs the policy id");
            }
            auto existing = store.find(id);
            if (!existing.has_value())
            {
                throw Exception("No schema policy with id " + std::to_string(id));
            }
            auto topicFilter = input.m_topic_filter.asString();
            auto schemaJson = input.m_schema_json.asString();
            auto policyAction = input.m_policy_action.asString();
            auto redirectTopic = input.m_redirect_topic.asString();
            auto userProperties = input.m_user_properties.isNull() ? existing->m_userProperties
                                                                   : std::string(input.m_user_properties.asString().c_str());
            auto newName = name.empty() ? std::string(existing->m_name.c_str()) : std::string(name.c_str());
            if (topicFilter.empty())
            {
                topicFilter = existing->m_topicFilter;
            }
            if (schemaJson.empty())
            {
                schemaJson = existing->m_schemaJson;
            }
            if (policyAction.empty())
            {
                policyAction = SchemaPolicyStore::actionName(existing->m_action);
            }
            if (redirectTopic.empty())
            {
                redirectTopic = existing->m_redirectTopic;
            }
            if (policyAction != "reject" && policyAction != "redirect" &&
                policyAction != "drop" && policyAction != "disconnect")
            {
                throw Exception("Unknown policy action '" + std::string(policyAction.c_str()) + "': expected reject, redirect, drop or disconnect");
            }
            const auto actionEnum = SchemaPolicyStore::actionFromName(std::string(policyAction.c_str()));
            if (actionEnum == SchemaPolicyStore::Action::Redirect && redirectTopic.empty())
            {
                throw Exception("A redirect policy needs a redirect topic");
            }
            if (actionEnum != SchemaPolicyStore::Action::Redirect)
            {
                if (!input.m_user_properties.isNull() && !input.m_user_properties.asString().empty())
                {
                    throw Exception("User properties are only supported with the redirect action");
                }
                userProperties.clear();
            }

            SchemaPolicyStore::Row row = *existing;
            row.m_name = newName;
            if (!input.m_enabled.isNull())
            {
                row.m_enabled = input.m_enabled.asBool();
            }
            row.m_topicFilter = std::string(topicFilter.c_str());
            row.m_schemaJson = std::string(schemaJson.c_str());
            row.m_action = actionEnum;
            row.m_redirectTopic = actionEnum == SchemaPolicyStore::Action::Redirect ? std::string(redirectTopic.c_str()) : "";
            row.m_userProperties = std::string(userProperties.c_str());

            auto prospective = store.list();
            for (auto& candidate: prospective)
            {
                if (candidate.m_id == row.m_id)
                {
                    candidate = row;
                    break;
                }
            }
            validateProspective(prospective);

            store.update(row);
            auditTarget = row.m_name;
        }
        else if (action == "delete")
        {
            if (id <= 0)
            {
                throw Exception("A delete needs the policy id");
            }
            auto existing = store.find(id);
            if (!existing.has_value())
            {
                throw Exception("No schema policy with id " + std::to_string(id));
            }
            store.remove(id);
            auditTarget = existing->m_name;
        }
        else if (action == "set_enabled")
        {
            if (id <= 0)
            {
                throw Exception("A set_enabled needs the policy id");
            }
            auto existing = store.find(id);
            if (!existing.has_value())
            {
                throw Exception("No schema policy with id " + std::to_string(id));
            }
            store.setEnabled(id, input.m_enabled.asBool());
            auditTarget = existing->m_name;
        }
        else if (action != "list")
        {
            throw Exception("Unknown action: " + action);
        }

        // Reload the publish path after any mutating action, then answer with the state as it stands.
        if (mutating)
        {
            if (auto* liveServer = server())
            {
                liveServer->reloadSchemaPolicies();
            }
        }

        // Rebuild the list from the store, showing the state just left, counters from the live path.
        if (action != "get")
        {
            responseRows = store.list();
        }
        std::map<std::string, PublishSchemaPolicies::RuleStat> liveStats;
        if (auto* liveServer = server())
        {
            if (const auto policies = liveServer->publishSchemaPolicies())
            {
                for (const auto& stat: policies->stats())
                {
                    liveStats[stat.name] = stat;
                }
            }
        }
        for (const auto& row: responseRows)
        {
            CSchemaPolicy one;
            one.m_id = row.m_id;
            one.m_name = row.m_name;
            one.m_enabled = row.m_enabled;
            one.m_topic_filter = row.m_topicFilter;
            one.m_schema_json = row.m_schemaJson;
            one.m_action = SchemaPolicyStore::actionName(row.m_action);
            if (!row.m_redirectTopic.empty())
            {
                one.m_redirect_topic = row.m_redirectTopic;
            }
            if (!row.m_userProperties.empty())
            {
                one.m_user_properties = row.m_userProperties;
            }
            if (const auto found = liveStats.find(row.m_name); found != liveStats.end())
            {
                one.m_evaluated = static_cast<int>(found->second.evaluated);
                one.m_rejected = static_cast<int>(found->second.rejected);
                one.m_redirected = static_cast<int>(found->second.redirected);
                one.m_dropped = static_cast<int>(found->second.dropped);
                one.m_disconnected = static_cast<int>(found->second.disconnected);
            }
            output.m_list.push_back(one);
        }

        if (mutating)
        {
            auditEvent(caller.m_username, "schema_policy." + std::string(action.c_str()), auditTarget, authentication);
        }
        output.m_result.m_success = true;
        output.m_message = mutating ? String("Changes are accepted")
                                    : action == "get" ? String("Schema policy listed") : String("Schema policies listed");
    }
    catch (const sptk::HTTPException&) { throw; }
    catch (const Exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.message();
    }
    catch (const std::exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.what();
    }
}

void ControlService::BehaviourPolicyControl(const CBehaviourPolicyControl& input, CBehaviourPolicyControlResponse& output,
                                            sptk::HttpAuthentication* authentication)
{
    try
    {
        std::set<std::string> permissions;
        CUser caller;
        authenticate(authentication, caller, permissions);
        requirePermission(caller, permissions, "BehaviourPolicyControl", admin_permissions::edit_config, authentication);

        const auto action = input.m_action.asString();
        const bool mutating = action == "create" || action == "update" ||
                              action == "delete" || action == "set_enabled";
        if (mutating)
        {
            auditPrepare();
        }

        const auto settings = getSettings();
        if (!settings)
        {
            throw Exception("Settings are not loaded");
        }
        const auto pool = settings->accountsPool();
        if (!pool)
        {
            throw Exception("Behaviour policies need a configuration database");
        }

        BehaviourPolicyStore store(pool);
        store.createSchema();

        const auto name = input.m_name.asString();
        const auto id = input.m_id.asInt64();
        const auto limitInput = input.m_limit_per_second.asInteger();
        std::string auditTarget = name.empty() ? (id > 0 ? "id " + std::to_string(id) : "") : std::string(name.c_str());

        std::vector<BehaviourPolicyStore::Row> responseRows;

        if (action == "list")
        {
            // below
        }
        else if (action == "get")
        {
            std::optional<BehaviourPolicyStore::Row> found;
            if (id > 0)
            {
                found = store.find(id);
            }
            else if (!name.empty())
            {
                for (const auto& row: store.list())
                {
                    if (row.m_name == std::string(name.c_str()))
                    {
                        found = row;
                        break;
                    }
                }
            }
            else
            {
                throw Exception("A get needs the policy id or name");
            }
            if (!found.has_value())
            {
                throw Exception(id > 0 ? "No behaviour policy with id " + std::to_string(id)
                                       : "No behaviour policy named '" + std::string(name.c_str()) + "'");
            }
            responseRows.push_back(*found);
        }
        else if (action == "create")
        {
            const auto kind = input.m_kind.asString();
            const auto policyAction = input.m_policy_action.asString();
            if (name.empty())
            {
                throw Exception("A behaviour policy needs a name");
            }
            if (kind.empty())
            {
                throw Exception("A behaviour policy needs a kind");
            }
            if (policyAction.empty())
            {
                throw Exception("A behaviour policy needs a policy action");
            }
            BehaviourPolicyStore::Kind kindEnum;
            try
            {
                kindEnum = BehaviourPolicyStore::kindFromName(std::string(kind.c_str()));
            }
            catch (const Exception& e)
            {
                throw Exception(e.what());
            }
            BehaviourPolicyStore::Action actionEnum;
            try
            {
                actionEnum = BehaviourPolicyStore::actionFromName(std::string(policyAction.c_str()));
            }
            catch (const Exception& e)
            {
                throw Exception(e.what());
            }
            int limit = kindEnum == BehaviourPolicyStore::Kind::PublishRate ? limitInput : 0;
            // An explicit limit for a duplicate policy is an error, not a force-to-zero.
            if (kindEnum == BehaviourPolicyStore::Kind::Duplicate && !input.m_limit_per_second.isNull() && limitInput != 0)
            {
                throw Exception("limit_per_second must be 0 for a duplicate policy, got " + std::to_string(limitInput));
            }

            BehaviourPolicyStore::Row row;
            row.m_name = std::string(name.c_str());
            row.m_enabled = !input.m_enabled.isNull() ? input.m_enabled.asBool() : true;
            row.m_kind = kindEnum;
            row.m_action = actionEnum;
            row.m_limitPerSecond = limit;
            // The store's validate() is the single rule: name, kind/action per kind, limit range,
            // duplicate name and one enabled policy per kind.
            row.m_id = store.insert(row);
            auditTarget = row.m_name;
        }
        else if (action == "update")
        {
            if (id <= 0)
            {
                throw Exception("An update needs the policy id");
            }
            auto existing = store.find(id);
            if (!existing.has_value())
            {
                throw Exception("No behaviour policy with id " + std::to_string(id));
            }
            auto newName = name.empty() ? std::string(existing->m_name.c_str()) : std::string(name.c_str());
            auto newKind = existing->m_kind;
            if (const auto kind = input.m_kind.asString(); !kind.empty())
            {
                try
                {
                    newKind = BehaviourPolicyStore::kindFromName(std::string(kind.c_str()));
                }
                catch (const Exception& e)
                {
                    throw Exception(e.what());
                }
            }
            auto newAction = existing->m_action;
            if (const auto policyAction = input.m_policy_action.asString(); !policyAction.empty())
            {
                try
                {
                    newAction = BehaviourPolicyStore::actionFromName(std::string(policyAction.c_str()));
                }
                catch (const Exception& e)
                {
                    throw Exception(e.what());
                }
            }
            int newLimit = existing->m_limitPerSecond;
            if (!input.m_limit_per_second.isNull())
            {
                newLimit = limitInput;
            }
            BehaviourPolicyStore::Row row = *existing;
            row.m_name = newName;
            row.m_kind = newKind;
            row.m_action = newAction;
            row.m_limitPerSecond = newLimit;
            if (!input.m_enabled.isNull())
            {
                row.m_enabled = input.m_enabled.asBool();
            }
            store.update(row);
            auditTarget = row.m_name;
        }
        else if (action == "delete")
        {
            if (id <= 0)
            {
                throw Exception("A delete needs the policy id");
            }
            auto existing = store.find(id);
            if (!existing.has_value())
            {
                throw Exception("No behaviour policy with id " + std::to_string(id));
            }
            store.remove(id);
            auditTarget = existing->m_name;
        }
        else if (action == "set_enabled")
        {
            if (id <= 0)
            {
                throw Exception("A set_enabled needs the policy id");
            }
            if (input.m_enabled.isNull())
            {
                throw Exception("A set_enabled needs the enabled flag");
            }
            auto existing = store.find(id);
            if (!existing.has_value())
            {
                throw Exception("No behaviour policy with id " + std::to_string(id));
            }
            store.setEnabled(id, input.m_enabled.asBool());
            auditTarget = existing->m_name;
        }
        else
        {
            throw Exception("Unknown action: " + action);
        }

        // Reload the publish path after any mutating action, then answer with the state as it stands.
        if (mutating)
        {
            if (auto* liveServer = server())
            {
                liveServer->reloadBehaviourPolicies();
                if (const auto runningCluster = liveServer->cluster())
                {
                    runningCluster->notifyBehaviourPoliciesChanged();
                }
            }
        }

        // Rebuild the list from the store, showing the state just left, counters from the live path.
        if (action != "get")
        {
            responseRows = store.list();
        }
        std::map<int, int> liveTriggered;
        if (auto* liveServer = server())
        {
            if (const auto policies = liveServer->behaviourPolicies())
            {
                if (const auto stats = liveServer->systemStatistics())
                {
                    if (policies->m_duplicatePolicyId > 0)
                    {
                        liveTriggered[policies->m_duplicatePolicyId] =
                            static_cast<int>(stats->getValue(SystemStatistics::SysTopicKind::BrokerMessagesDuplicate));
                    }
                    if (policies->m_publishRatePolicyId > 0)
                    {
                        liveTriggered[policies->m_publishRatePolicyId] =
                            static_cast<int>(stats->getValue(SystemStatistics::SysTopicKind::BrokerMessagesRateLimited));
                    }
                }
            }
        }
        for (const auto& row: responseRows)
        {
            CBehaviourPolicy one;
            one.m_id = row.m_id;
            one.m_name = row.m_name;
            one.m_enabled = row.m_enabled;
            one.m_kind = BehaviourPolicyStore::kindName(row.m_kind);
            one.m_policy_action = BehaviourPolicyStore::actionName(row.m_action);
            one.m_limit_per_second = row.m_limitPerSecond;
            if (const auto found = liveTriggered.find(row.m_id); found != liveTriggered.end())
            {
                one.m_triggered = found->second;
            }
            output.m_list.push_back(one);
        }

        if (mutating)
        {
            auditEvent(caller.m_username, "behaviour_policy." + std::string(action.c_str()), auditTarget, authentication);
        }
        output.m_result.m_success = true;
        output.m_message = mutating ? String("Changes are accepted")
                                    : action == "get" ? String("Behaviour policy listed") : String("Behaviour policies listed");
    }
    catch (const sptk::HTTPException&) { throw; }
    catch (const Exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.message();
    }
    catch (const std::exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.what();
    }
}



void ControlService::TransformationPolicyControl(const CTransformationPolicyControl& input,
                                                 CTransformationPolicyControlResponse& output,
                                                 sptk::HttpAuthentication* authentication)
{
    try
    {
        std::set<std::string> permissions;
        CUser caller;
        authenticate(authentication, caller, permissions);
        requirePermission(caller, permissions, "TransformationPolicyControl", admin_permissions::edit_config, authentication);

        const auto action = input.m_action.asString();
        const bool mutating = action == "create" || action == "update" ||
                              action == "delete" || action == "set_enabled";
        if (mutating)
        {
            auditPrepare();
        }

        const auto settings = getSettings();
        if (!settings)
        {
            throw Exception("Settings are not loaded");
        }
        const auto pool = settings->accountsPool();
        if (!pool)
        {
            throw Exception("Transformation policies need a configuration database");
        }

        TransformationPolicyStore store(pool);
        store.createSchema();

        const auto name = input.m_name.asString();
        const auto id = input.m_id.asInt64();
        std::string auditTarget = name.empty() ? (id > 0 ? "id " + std::to_string(id) : "") : std::string(name.c_str());

        const auto validateProspective = [](const std::vector<TransformationPolicyStore::Row>& prospective)
        {
            // Disabled rows are compiled too: a script saved broken would only surface when
            // somebody enables it.
            std::vector<PublishTransformations::RuleInput> inputs;
            for (const auto& row: prospective)
            {
                inputs.push_back({row.m_name, row.m_topicFilter, row.m_script});
            }
            try
            {
                (void)PublishTransformations::fromInputs(inputs);
            }
            catch (const std::exception& error)
            {
                throw Exception(std::string("The policy is not usable: ") + error.what());
            }
        };

        std::vector<TransformationPolicyStore::Row> responseRows;

        if (action == "list")
        {
            // below
        }
        else if (action == "get")
        {
            std::optional<TransformationPolicyStore::Row> found;
            if (id > 0)
            {
                found = store.find(id);
            }
            else if (!name.empty())
            {
                for (const auto& row: store.list())
                {
                    if (row.m_name == std::string(name.c_str()))
                    {
                        found = row;
                        break;
                    }
                }
            }
            else
            {
                throw Exception("A get needs the policy id or name");
            }
            if (!found.has_value())
            {
                throw Exception(id > 0 ? "No transformation policy with id " + std::to_string(id)
                                       : "No transformation policy named '" + std::string(name.c_str()) + "'");
            }
            responseRows.push_back(*found);
        }
        else if (action == "create")
        {
            const auto topicFilter = input.m_topic_filter.asString();
            const auto script = input.m_script.asString();
            if (name.empty())
            {
                throw Exception("A transformation policy needs a name");
            }
            if (topicFilter.empty())
            {
                throw Exception("A transformation policy needs a topic filter");
            }
            if (script.empty())
            {
                throw Exception("A transformation policy needs a script");
            }
            TransformationPolicyStore::Row row;
            row.m_name = std::string(name.c_str());
            row.m_enabled = !input.m_enabled.isNull() ? input.m_enabled.asBool() : true;
            row.m_topicFilter = std::string(topicFilter.c_str());
            row.m_script = std::string(script.c_str());
            auto prospective = store.list();
            prospective.push_back(row);
            validateProspective(prospective);
            store.insert(row);
            auditTarget = row.m_name;
        }
        else if (action == "update")
        {
            if (id <= 0)
            {
                throw Exception("An update needs the policy id");
            }
            auto existing = store.find(id);
            if (!existing.has_value())
            {
                throw Exception("No transformation policy with id " + std::to_string(id));
            }
            auto topicFilter = input.m_topic_filter.asString();
            auto script = input.m_script.asString();
            TransformationPolicyStore::Row row = *existing;
            if (!name.empty())
            {
                row.m_name = std::string(name.c_str());
            }
            if (!input.m_enabled.isNull())
            {
                row.m_enabled = input.m_enabled.asBool();
            }
            if (!topicFilter.empty())
            {
                row.m_topicFilter = std::string(topicFilter.c_str());
            }
            if (!script.empty())
            {
                row.m_script = std::string(script.c_str());
            }
            auto prospective = store.list();
            for (auto& candidate: prospective)
            {
                if (candidate.m_id == row.m_id)
                {
                    candidate = row;
                    break;
                }
            }
            validateProspective(prospective);
            store.update(row);
            auditTarget = row.m_name;
        }
        else if (action == "delete")
        {
            if (id <= 0)
            {
                throw Exception("A delete needs the policy id");
            }
            auto existing = store.find(id);
            if (!existing.has_value())
            {
                throw Exception("No transformation policy with id " + std::to_string(id));
            }
            store.remove(id);
            auditTarget = existing->m_name;
        }
        else if (action == "set_enabled")
        {
            if (id <= 0)
            {
                throw Exception("A set_enabled needs the policy id");
            }
            if (input.m_enabled.isNull())
            {
                throw Exception("A set_enabled needs the enabled flag");
            }
            auto existing = store.find(id);
            if (!existing.has_value())
            {
                throw Exception("No transformation policy with id " + std::to_string(id));
            }
            store.setEnabled(id, input.m_enabled.asBool());
            auditTarget = existing->m_name;
        }
        else
        {
            throw Exception("Unknown action: " + action);
        }

        if (mutating)
        {
            if (auto* liveServer = server())
            {
                liveServer->reloadTransformationPolicies();
                if (const auto runningCluster = liveServer->cluster())
                {
                    runningCluster->notifyTransformationPoliciesChanged();
                }
            }
        }

        if (action != "get")
        {
            responseRows = store.list();
        }
        std::map<std::string, PublishTransformations::RuleStat> liveStats;
        if (auto* liveServer = server())
        {
            if (const auto policies = liveServer->publishTransformations())
            {
                for (const auto& stat: policies->stats())
                {
                    liveStats[stat.name] = stat;
                }
            }
        }
        for (const auto& row: responseRows)
        {
            CTransformationPolicy one;
            one.m_id = row.m_id;
            one.m_name = row.m_name;
            one.m_enabled = row.m_enabled;
            one.m_topic_filter = row.m_topicFilter;
            one.m_script = row.m_script;
            if (const auto found = liveStats.find(row.m_name); found != liveStats.end())
            {
                one.m_evaluated = static_cast<int>(found->second.evaluated);
                one.m_transformed = static_cast<int>(found->second.transformed);
                one.m_failed = static_cast<int>(found->second.failed);
            }
            output.m_list.push_back(one);
        }

        if (mutating)
        {
            auditEvent(caller.m_username, "transformation_policy." + std::string(action.c_str()), auditTarget, authentication);
        }
        output.m_result.m_success = true;
        output.m_message = mutating ? String("Changes are accepted")
                                    : action == "get" ? String("Transformation policy listed")
                                                      : String("Transformation policies listed");
    }
    catch (const sptk::HTTPException&) { throw; }
    catch (const Exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.message();
    }
    catch (const std::exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.what();
    }
}

void ControlService::SparkplugControl(const CSparkplugControl& input, CSparkplugControlResponse& output,
                                      HttpAuthentication* authentication)
{
    try
    {
        std::set<std::string> permissions;
        CUser user;
        authenticate(authentication, user, permissions);
        requirePermission(user, permissions, "SparkplugControl",
                          admin_permissions::edit_config, authentication);

        const auto settings = getSettings();
        const auto action = input.m_action.asString();
        if (action == "get")
        {
            output.m_settings = settings->sparkplugSettings();
            output.m_result.m_success = true;
            return;
        }
        if (action != "set")
        {
            throw Exception("Unknown Sparkplug action: " + action);
        }
        if (input.m_settings.isNull())
        {
            throw Exception("Sparkplug settings are required.");
        }
        if (m_controller && m_controller->isMqttPaused())
        {
            throw Exception("MQTT is paused; resume MQTT before changing the configuration.");
        }
        auditPrepare();
        settings->setSparkplugSettings(input.m_settings);
        const auto applied = settings->sparkplugSettings();
        if (auto* liveServer = server())
        {
            liveServer->reloadSparkplugConfig();
        }
        const std::string target =
            std::string("enabled=") + ((!applied.m_enabled.isNull() && applied.m_enabled.asBool()) ? "true" : "false") +
            ",namespace=" + std::string(applied.m_namespace.asString().c_str()) +
            ",rewrite_ndeath_timestamp=" +
            ((!applied.m_rewrite_ndeath_timestamp.isNull() && applied.m_rewrite_ndeath_timestamp.asBool()) ? "true" : "false") +
            ",validate_payloads=" +
            ((!applied.m_validate_payloads.isNull() && applied.m_validate_payloads.asBool()) ? "true" : "false") +
            ",invalid_action=" + std::string(applied.m_invalid_action.isNull() ? "log" : applied.m_invalid_action.asString().c_str()) +
            ",publish_json=" +
            ((!applied.m_publish_json.isNull() && applied.m_publish_json.asBool()) ? "true" : "false") +
            ",fanout_metrics=" +
            ((!applied.m_fanout_metrics.isNull() && applied.m_fanout_metrics.asBool()) ? "true" : "false");
        auditEvent(user.m_username, "sparkplug.set", target, authentication);
        output.m_settings = applied;
        output.m_result.m_success = true;
        output.m_message = "Sparkplug settings saved";
    }
    catch (const sptk::HTTPException&) { throw; }
    catch (const Exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.message();
    }
    catch (const std::exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.what();
    }
}

void ControlService::MqttAddonsControl(const CMqttAddonsControl& input, CMqttAddonsControlResponse& output,
                                       HttpAuthentication* authentication)
{
    try
    {
        std::set<std::string> permissions;
        CUser user;
        authenticate(authentication, user, permissions);
        requirePermission(user, permissions, "MqttAddonsControl",
                          admin_permissions::edit_config, authentication);

        const auto settings = getSettings();
        const auto action = input.m_action.asString();
        if (action == "get")
        {
            output.m_settings = settings->mqttAddonsSettings();
            output.m_result.m_success = true;
            return;
        }
        if (action != "set")
        {
            throw Exception("Unknown MQTT add-ons action: " + action);
        }
        if (input.m_settings.isNull())
        {
            throw Exception("MQTT add-ons settings are required.");
        }
        if (m_controller && m_controller->isMqttPaused())
        {
            throw Exception("MQTT is paused; resume MQTT before changing the configuration.");
        }
        auditPrepare();
        settings->setMqttAddonsSettings(input.m_settings);
        const auto applied = settings->mqttAddonsSettings();
        if (auto* liveServer = server())
        {
            liveServer->reloadMqttAddonsConfig();
        }
        const std::string target =
            std::string("expired=") + ((!applied.m_expired_enabled.isNull() && applied.m_expired_enabled.asBool()) ? "true" : "false") +
            ",dropped=" + ((!applied.m_dropped_enabled.isNull() && applied.m_dropped_enabled.asBool()) ? "true" : "false") +
            ",dead=" + ((!applied.m_dead_enabled.isNull() && applied.m_dead_enabled.asBool()) ? "true" : "false") +
            ",client_lifecycle=" + ((!applied.m_client_lifecycle_enabled.isNull() && applied.m_client_lifecycle_enabled.asBool()) ? "true" : "false") +
            ",lifecycle_identifier=" + std::string(applied.m_lifecycle_identifier.isNull() ? "client-id" : applied.m_lifecycle_identifier.asString().c_str()) +
            ",client_groups=" + std::to_string(std::string(applied.m_client_groups.isNull() ? "" : applied.m_client_groups.asString().c_str()).size()) + " bytes" +
            ",declared_shared_subscriptions=" +
            std::to_string(std::string(applied.m_declared_shared_subscriptions.isNull() ? "" : applied.m_declared_shared_subscriptions.asString().c_str()).size()) + " bytes";
        auditEvent(user.m_username, "mqtt_addons.set", target, authentication);
        output.m_settings = applied;
        output.m_result.m_success = true;
        output.m_message = "MQTT add-ons settings saved";
    }
    catch (const sptk::HTTPException&) { throw; }
    catch (const Exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.message();
    }
    catch (const std::exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.what();
    }
}

void ControlService::UserGroupControl(const CUserGroupControl& input, CUserGroupControlResponse& output,
                                      HttpAuthentication* authentication)
{
    try
    {
        std::set<std::string> permissions;
        CUser caller;
        authenticate(authentication, caller, permissions);
        requirePermission(caller, permissions, "UserGroupControl",
                          admin_permissions::manage_users, authentication);

        auto& groups = getSettings()->userManager();
        const auto action = input.m_action.asString();
        const bool mutating = action == "add" || action == "update" || action == "remove";
        if (mutating)
        {
            auditPrepare();
        }
        Strings groupPermissions;
        if (!input.m_group.isNull())
        {
            for (const auto& permission: input.m_group.m_permissions)
            {
                groupPermissions.push_back(String(permission.asString()));
            }
        }

        if (action == "add")
        {
            for (const auto& permission: groupPermissions)
            {
                if (!admin_permissions::isValid(permission.c_str()))
                {
                    throw Exception("Unknown administrative permission: " + std::string(permission.c_str()));
                }
            }
            const auto name = String(input.m_group.m_name.asString());
            groups.addGroup(name);
            if (!groupPermissions.empty())
            {
                groups.setGroupPermissions(name, groupPermissions);
            }
        }
        else if (action == "update")
        {
            groups.setGroupPermissions(String(input.m_group.m_name.asString()), groupPermissions);
        }
        else if (action == "remove")
        {
            // The memberships go with it, by the cascade the schema declares. The accounts stay:
            // removing a group is about who may do what, not about who exists.
            groups.removeGroup(String(input.m_group.m_name.asString()));
        }
        else if (action == "list")
        {
            output.m_list = groups.getGroups();
        }

        // Group membership decides what an account may do, so the same reasoning as for accounts
        // themselves: an extension that cached the answer has to be told the question changed.
        if (action != "list")
        {
            if (const auto runningServer = server())
            {
                runningServer->reloadAclRules();
                runningServer->accountsChanged();
                if (const auto cluster = runningServer->cluster())
                {
                    cluster->notifyAccountsChanged();
                }
            }
        }

        if (mutating)
        {
            const auto target = std::string(input.m_group.m_name.asString().c_str());
            const auto detail = action == "update" || action == "add" && !groupPermissions.empty()
                                    ? "permissions: " + joinStrings(groupPermissions)
                                    : std::string();
            auditEvent(caller.m_username, "group." + action, target, authentication, true, detail);
        }

        output.m_result.m_success = true;
    }
    catch (const sptk::HTTPException&) { throw; }
    catch (const Exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.message();
    }
    catch (const std::exception& e)
    {
        // Backstop, as elsewhere here: anything that is not an sptk::Exception would otherwise
        // escape and leave the caller waiting for a response that never comes.
        output.m_result.m_success = false;
        output.m_result.m_description = e.what();
    }
}

void ControlService::UserControl(const CUserControl& input, CUserControlResponse& output, HttpAuthentication* authentication)
{
    try
    {
        std::set<std::string> permissions;
        CUser user;
        authenticate(authentication, user, permissions);
        requirePermission(user, permissions, "UserControl",
                          admin_permissions::manage_users, authentication);

        const auto settings = getSettings();
        const auto action = input.m_action.asString();
        const bool mutating = action == "add" || action == "modify" || action == "remove" || action == "import-apply";
        if (mutating)
        {
            auditPrepare();
        }
        // Membership is sent whole by the screen; an older client that sends no group list means
        // "leave the membership alone" on modify, and the automatic Default membership on add.
        const auto groupNames = [](const CUser& account)
        {
            Strings names;
            for (const auto& group: account.m_groups)
            {
                names.push_back(String(group.asString()));
            }
            return names;
        };

        if (input.m_action.asString() == "add")
        {
            if (!input.m_user.isNull())
            {
                if (input.m_user.m_groups.empty())
                {
                    settings->userManager().addUser(input.m_user);
                }
                else
                {
                    settings->userManager().addUserWithGroups(input.m_user, groupNames(input.m_user));
                }
            }

            if (!input.m_allow_anonymous.isNull())
            {
                settings->userManager().allowAnonymous(input.m_allow_anonymous);
            }
        }
        else if (input.m_action.asString() == "modify")
        {
            if (!input.m_user.isNull())
            {
                if (input.m_user.m_groups.empty())
                {
                    settings->userManager().modifyUser(input.m_user);
                }
                else
                {
                    settings->userManager().modifyUserWithGroups(input.m_user, groupNames(input.m_user));
                }
            }

            if (!input.m_allow_anonymous.isNull())
            {
                settings->userManager().allowAnonymous(input.m_allow_anonymous);
            }
        }
        else if (input.m_action.asString() == "remove")
        {
            settings->userManager().removeUser(input.m_user);
        }
        else if (input.m_action.asString() == "import-plan" || input.m_action.asString() == "import-apply")
        {
            const string content = input.m_content.isNull() ? string() : string(input.m_content.asString().c_str());
            if (content.empty())
            {
                throw Exception("The import has no content.");
            }

            set<std::string> existing;
            for (const auto& account: settings->userManager().getUsers("", false))
            {
                existing.insert(account.m_username.asString().c_str());
            }

            const auto entries = PasswordImport::parse(content);
            auto       plan = PasswordImport::plan(entries, existing);
            const auto planJson = PasswordImport::toJson(plan);
            output.m_plan = planJson.c_str();
            output.m_new_count = static_cast<int>(plan.m_new.size());
            output.m_existing_count = static_cast<int>(plan.m_existing.size());
            output.m_unsupported_count = static_cast<int>(plan.m_unsupported.size());
            output.m_invalid_count = static_cast<int>(plan.m_invalid.size());

            if (input.m_action.asString() == "import-apply")
            {
                for (const auto& entry: plan.m_new)
                {
                    CUser imported;
                    imported.m_username = entry.m_username;
                    imported.m_password = entry.m_plaintext
                        ? PasswordHash::hash(entry.m_verifier, settings->userManager().passwordIterations())
                        : String(entry.m_verifier);
                    imported.m_is_enabled = true;
                    settings->userManager().addUser(imported);
                }
                output.m_new_count = static_cast<int>(plan.m_new.size());
            }
        }
        else if (input.m_action.asString() == "list")
        {
            output.m_list = getSettings()->userManager().getUsers(input.m_filter, true);

            // Gathered before anything is put in the answer. Filling the answer as they are
            // collected leaves it half-built when one of them fails - accounts present, their
            // groups not - and a caller that does not check whether the call succeeded then shows
            // accounts that look as though they belong to nothing.
            for (auto& listed: output.m_list)
            {
                // The screen shows an account and its groups together and sends them back the same
                // way, so the list has to carry them. Filled from the database and not added to:
                // the database is what the membership is, and whatever the record happens to carry
                // is only what somebody last sent.
                listed.m_groups.clear();
                for (const auto& group: getSettings()->userManager().groupsOf(listed.m_username.asString()))
                {
                    WSString name;
                    name = group;
                    listed.m_groups.push_back(name);
                }
            }
            output.m_allow_anonymous = getSettings()->userManager().isAllowAnonymous();
        }

        // Whoever authenticates against these accounts is holding answers that have just stopped
        // being true. Told here, on the path that changed them: an extension caches a verified
        // password because the KDF cannot be paid per connection, and without this a revoked
        // account goes on connecting for as long as that cache lives.
        if (input.m_action.asString() != "list")
        {
            if (const auto runningServer = server())
            {
                runningServer->accountsChanged();
                if (const auto cluster = runningServer->cluster())
                {
                    if (!input.m_user.isNull() && (input.m_action.asString() == "add" || input.m_action.asString() == "modify" || input.m_action.asString() == "remove"))
                    {
                        const auto action = input.m_action.asString() == "add" ? 'A' :
                                            input.m_action.asString() == "modify" ? 'U' : 'D';
                        const auto username = input.m_user.m_username.asString();
                        const auto id = action == 'A' ? settings->userManager().findUser(username).m_id.asInt64() :
                                                        input.m_user.m_id.asInt64();
                        cluster->notifyUserChanged(action, id, username,
                                                   DateTime::Now().isoDateTimeString(DateTime::PrintAccuracy::MILLISECONDS, true));
                    }
                    else
                    {
                        cluster->notifyAccountsChanged();
                    }
                }
            }
        }

        // A password given to the administrator here ends the same state the setup page ends:
        // the interface stops answering on the loopback address alone. Asked for from this page
        // too, because a server that has never been set up can be given its password from
        // either. Nothing changes when the address does not, and the controller logs a rebind
        // it could not do - which is why the answer is not examined here: the accounts were
        // changed either way, and that is what this call reports on.
        if (input.m_action.asString() != "list")
        {
            string reason;
            m_controller->moveControlService(
                static_cast<uint16_t>(settings->m_web_service.m_listener_port.asInteger()), reason);
        }

        if (mutating)
        {
            if (action == "import-apply")
            {
                auditEvent(user.m_username, "users.import", "password file", authentication);
            }
            else if (!input.m_user.isNull())
            {
                std::string detail;
                if ((action == "add" || action == "modify") && !input.m_user.m_groups.empty())
                {
                    detail = "groups: " + joinStrings(groupNames(input.m_user));
                }
                auditEvent(user.m_username, "user." + action,
                           std::string(input.m_user.m_username.asString().c_str()), authentication, true,
                           detail);
            }
            else if (!input.m_allow_anonymous.isNull())
            {
                auditEvent(user.m_username, "authentication.set", "allow_anonymous", authentication);
            }
        }

        output.m_result.m_success = true;
    }
    catch (const sptk::HTTPException&) { throw; }
    catch (const Exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.message();
    }
    catch (const std::exception& e)
    {
        // Backstop: anything thrown here that is not an sptk::Exception would otherwise escape
        // the handler and leave the caller waiting for a response that never comes, rather than
        // showing the reason.
        output.m_result.m_success = false;
        output.m_result.m_description = e.what();
    }
}

void ControlService::ExportUsers(const CExportUsers& input, CExportUsersResponse& output, HttpAuthentication* authentication)
{
    try
    {
        std::set<std::string> permissions;
        CUser user;
        authenticate(authentication, user, permissions);
        requirePermission(user, permissions, "ExportUsers",
                          admin_permissions::manage_users, authentication);
        auditPrepare(true);

        // The only operation that answers with verifiers. UserControl list masks them for the
        // screen; an export needs the stored value to write a file another XMQ node can import.
        // The caller is an administrator, and the answer is meant to be kept as a secret.
        int withoutPassword = 0;
        for (const auto& account: getSettings()->userManager().getUsers(input.m_filter, false))
        {
            if (account.m_password.asString().empty())
            {
                // An account whose password was never set cannot sign in, and a line without a
                // verifier is not something an import would accept. Counted, not written.
                ++withoutPassword;
                continue;
            }
            output.m_list.push_back(account);
        }
        output.m_without_password_count = withoutPassword;
        auditEvent(user.m_username, "users.export", "accounts", authentication);
        output.m_result.m_success = true;
    }
    catch (const sptk::HTTPException&) { throw; }
    catch (const Exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.message();
    }
    catch (const std::exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.what();
    }
}

namespace {

/**
 * @brief Close the address a listener serves on - its port, or its socket file.
 *
 * Used where a listener is dropped or rebound: removing by address has to name the address the
 * listener actually had, and a Unix-domain listener has a path where a port would be.
 */
void closeListenerAddress(Server& server, const CListener& listener)
{
    const auto path = listener.m_path.asString();
    if (path.empty())
    {
        if (!listener.m_socket_domain.isNull() && listener.m_socket_domain.asString() == "ipv6")
        {
            server.removeIpv6Listener(static_cast<uint16_t>(listener.m_port.asInteger()));
            return;
        }
        server.removeListener({listener.m_bind_ip.asString().empty() ? String("0.0.0.0")
                                                                    : listener.m_bind_ip.asString(),
                               static_cast<uint16_t>(listener.m_port.asInteger())});
        return;
    }
    server.removeUnixListener(path);
}

} // namespace

void ControlService::ListenerControl(const CListenerControl& input, CListenerControlResponse& output, HttpAuthentication* authentication)
{
    try
    {
        std::set<std::string> permissions;
        CUser user;
        authenticate(authentication, user, permissions);
        requirePermission(user, permissions, "ListenerControl",
                          admin_permissions::edit_config, authentication);

        const auto   action = input.m_action.asString();
        const bool   mutating = action == "add" || action == "modify" || action == "remove";
        if (mutating)
        {
            auditPrepare();
        }
        const auto   settings = getSettings();
        auto         listener = input.m_listener;
        // The protocol is stored as the enumeration the schema says: MQTT, MQTT+SSL, MQTT+WS or
        // MQTT+WSS. A caller that spells it in lower case - the test and any hand-built request -
        // is normalised here, at the interface, so the value the listener holds and the value the
        // node's row stores are the same word. The comparisons below and the settings layer read
        // the protocol in upper case already; this makes the stored one agree.
        if (!listener.m_protocol.isNull())
        {
            listener.m_protocol = listener.m_protocol.asString().toUpperCase();
        }
        // Thread count is optional on the wire. One accept thread is the safe default for a
        // listener added through the control API when the caller does not specify it.
        if (listener.m_threads.isNull())
        {
            listener.m_threads = 1;
        }
        const auto   unixPath = listener.m_path.asString();
        const auto   port = static_cast<uint16_t>(listener.m_port.asInteger());
        const auto   listenerKey = unixPath.empty() ? tcpListenerKey(port) : unixListenerKey(unixPath);
        // "port 1883" or "socket /run/xmq/xmq.sock": a Unix-domain listener has neither host nor
        // port, and every message below names it the way a person reads it.
        const auto   listenerText = unixPath.empty() ? "port " + to_string(port) : "socket " + unixPath;
        const string bindIp = listener.m_bind_ip.asString().empty() ? string("0.0.0.0") : listener.m_bind_ip.asString().c_str();

        // The configuration is written whether MQTT is running. Only opening and closing
        // the port needs a server, and a stopped one opens whatever it finds configured when it
        // is started.
        const auto runningServer = server();

        if (action == "add" || action == "modify")
        {
            // The listener's TLS material is checked before anything is applied: saving a
            // listener whose certificate does not exist would leave the interface showing a
            // port that cannot open. One line per problem, context and all - the same words
            // the start and --check-config use. A TLS file on a plain listener is left to
            // the listener validation below, which names the protocol.
            const auto protocol = listener.m_protocol.asString().toUpperCase();
            if ((protocol == "MQTT+SSL" || protocol == "MQTT+WSS") &&
                (!listener.m_certfile.asString().empty() || !listener.m_keyfile.asString().empty() ||
                 !listener.m_cafile.asString().empty() || !listener.m_crlfile.asString().empty()))
            {
                const auto problems = checkTlsMaterial(listener.m_certfile.asString(),
                                                       listener.m_keyfile.asString(),
                                                       listener.m_cafile.asString(),
                                                       listener.m_crlfile.asString());
                if (!problems.empty())
                {
                    const auto context = "Listener '" + listener.m_name.asString() + "' (" + protocol +
                                         " " + listenerText + "): ";
                    string description;
                    for (const auto& problem: problems)
                    {
                        description += context + problem + "\n";
                    }
                    throw Exception(description);
                }
            }
            // The address the listener had before this change. A modify that moves a listener from
            // one port or path to another has to close the old address too, or that listener keeps
            // serving - and a socket file keeps existing - until the next start. Read before the
            // change, from the copy the settings hold, and only for an existing listener.
            std::optional<CListener> previous;
            if (action == "modify")
            {
                for (const auto& existing: settings->m_connections.m_listener)
                {
                    if (existing.m_id.asInt64() == listener.m_id.asInt64())
                    {
                        previous = existing;
                    }
                }
            }

            settings->listenerControl(action, listener);
            if (runningServer)
            {
                const auto connectionType = connectionTypeForProtocol(listener.m_protocol.asString());
                // Rebind: whichever addresses the listener has or had are dropped and the current
                // one is reopened with the new settings.
                if (previous)
                {
                    closeListenerAddress(*runningServer, *previous);
                }
                closeListenerAddress(*runningServer, listener);
                // Disabling a listener takes effect at once: the address is dropped and not reopened.
                runningServer->rebuildListenerWhitelists();
                runningServer->rebuildListenerProxyProtocols();
                runningServer->rebuildListenerSecurity();
                // The keys before the port: the accept path resolves a listener's material from
                // the map rebuilt here, and a port opened first would answer its first client
                // with the global certificate until the rebuild landed.
                runningServer->rebuildListenerTls();
                // Fail closed: a port whose material could not be built is not opened with the
                // global certificate instead; the rebuild logged why.
                if ((listener.m_enable.isNull() || listener.m_enable.asBool()) &&
                    !runningServer->listenerTlsFailed(listenerKey))
                {
                    if (!unixPath.empty())
                    {
                        runningServer->addUnixListener(connectionType, unixPath);
                    }
                    else if (!listener.m_socket_domain.isNull() &&
                             listener.m_socket_domain.asString() == "ipv6")
                    {
                        const auto bindIp6 = listener.m_bind_ip.asString().empty() ||
                                                     listener.m_bind_ip.asString() == "0.0.0.0"
                                                 ? std::string("::")
                                                 : std::string(listener.m_bind_ip.asString());
                        runningServer->addIpv6Listener(connectionType, bindIp6, port,
                                                       static_cast<uint16_t>(listener.m_threads.asInteger()));
                    }
                    else
                    {
                        runningServer->addListener(connectionType, {bindIp, port}, static_cast<uint16_t>(listener.m_threads.asInteger()));
                    }
                }
            }
        }
        else if (action == "remove")
        {
            settings->listenerControl(action, listener);
            if (runningServer)
            {
                closeListenerAddress(*runningServer, listener);
                runningServer->rebuildListenerWhitelists();
                runningServer->rebuildListenerProxyProtocols();
                runningServer->rebuildListenerSecurity();
                runningServer->rebuildListenerTls();
            }
        }
        else if (action == "list")
        {
            output.m_list = getSettings()->m_connections.m_listener;
        }
        if (mutating)
        {
            const std::string listenerName(listener.m_name.asString().c_str());
            const std::string target = listenerName.empty()
                                           ? std::string(listenerText.c_str())
                                           : listenerName + " (" + std::string(listenerText.c_str()) + ")";
            auditEvent(user.m_username, "listener." + action, target, authentication);
        }
        output.m_result.m_success = true;
    }
    catch (const sptk::HTTPException&) { throw; }
    catch (const Exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.message();
    }
    catch (const std::exception& e)
    {
        // Backstop: anything thrown here that is not an sptk::Exception would otherwise escape
        // the handler and leave the caller waiting for a response that never comes, rather than
        // showing the reason.
        output.m_result.m_success = false;
        output.m_result.m_description = e.what();
    }
}

namespace {

bool validTopicFilter(const String& filter)
{
    if (filter.empty())
    {
        return false;
    }
    const auto text = filter.c_str();
    size_t start = 0;
    while (true)
    {
        const auto slash = string(text).find('/', start);
        const auto level = string(text).substr(start, slash == string::npos ? string::npos : slash - start);

        // An empty level is legal MQTT - "/finance" has two - but a rule filter that names one is
        // far more often a typo than an intention, and the Permissions API and the import agree on
        // refusing it so that neither can create a rule the other would reject.
        if (level.empty())
        {
            return false;
        }
        if (level == "+")
        {
            // The single-level wildcard, valid as a whole level.
        }
        else if (level == "#")
        {
            return slash == string::npos;
        }
        else if (level.find_first_of("#+") != string::npos)
        {
            return false;
        }
        if (slash == string::npos)
        {
            return true;
        }
        start = slash + 1;
    }
}

CAclRule describeRule(const UserStore::AclRule& rule)
{
    CAclRule described;
    described.m_id = static_cast<int>(rule.m_id);
    described.m_group = rule.m_groupName;
    described.m_action = rule.m_action;
    described.m_deny = rule.m_deny;
    described.m_filter = rule.m_filter;
    described.m_source = rule.m_source;
    described.m_source_ref = rule.m_sourceRef;
    described.m_pattern = rule.m_pattern;
    described.m_order = rule.m_order;
    return described;
}

} // namespace

void ControlService::PermissionsControl(const CPermissionsControl& input, CPermissionsControlResponse& output,
                                        HttpAuthentication* authentication)
{
    try
    {
        std::set<std::string> permissions;
        CUser caller;
        authenticate(authentication, caller, permissions);
        requirePermission(caller, permissions, "PermissionsControl",
                          admin_permissions::manage_users, authentication);

        const auto storePointer = getSettings()->userManager().store();
        if (!storePointer)
        {
            throw Exception("Topic permissions need the accounts database, and it is not configured.");
        }
        UserStore& store = *storePointer;
        store.createSchema();

        // A response object can be reused by a caller; the list is this call's answer, not an
        // append to whatever was in the object before.
        output.m_rules.clear();

        const auto action = input.m_action.asString();
        const bool mutating = action == "add" || action == "remove" ||
                              action == "replace-policy" || action == "set-policy" ||
                              action == "import-apply";
        if (mutating)
        {
            auditPrepare();
        }
        std::string auditTarget;
        if (action == "add")
        {
            auditTarget = std::string(input.m_rule.m_group.asString().c_str()) + " " +
                          std::string(input.m_rule.m_action.asString().c_str()) + " " +
                          std::string(input.m_rule.m_filter.asString().c_str());
        }
        else if (action == "remove")
        {
            auditTarget = "rule " + std::to_string(input.m_rule_id.asInteger());
        }
        else if (action == "replace-policy")
        {
            auditTarget = std::string(input.m_subject.asString().c_str());
        }
        else if (action == "set-policy")
        {
            auditTarget = "default_deny";
        }
        else if (action == "import-apply")
        {
            auditTarget = std::string(input.m_format.asString().c_str()) + " import";
        }
        if (action == "list")
        {
            for (const auto& rule: store.aclRules())
            {
                output.m_rules.push_back(describeRule(rule));
            }
            output.m_default_deny = store.defaultDeny();
        }
        else if (action == "replace-policy")
        {
            const auto subject = input.m_subject.asString();
            const bool pattern = !input.m_subject_pattern.isNull() && input.m_subject_pattern.asBool();
            if (subject.empty())
            {
                throw Exception("A policy needs a subject.");
            }
            if (pattern && subject != "*")
            {
                throw Exception("A pattern policy applies to all clients and is stored under '*'.");
            }

            vector<UserStore::AclRule> entries;
            set<std::string>           keys;
            for (const auto& incoming: input.m_policy_rules)
            {
                const auto entryAction = incoming.m_action.asString();
                const auto filter = incoming.m_filter.asString();
                if (entryAction != "publish" && entryAction != "subscribe")
                {
                    throw Exception("A rule action is 'publish' or 'subscribe'.");
                }
                if (!validTopicFilter(filter))
                {
                    throw Exception("'" + String(filter) + "' is not a valid MQTT topic filter.");
                }
                const bool deny = incoming.m_deny.asBool();
                const auto key = std::string(entryAction.c_str()) + "|" + (deny ? "1" : "0") + "|" +
                                 std::string(filter.c_str());
                if (!keys.insert(key).second)
                {
                    throw Exception("The policy repeats a rule: " + String(filter));
                }
                entries.push_back({.m_groupName = subject,
                                   .m_action = entryAction,
                                   .m_deny = deny,
                                   .m_filter = filter,
                                   .m_source = "manual",
                                   .m_order = 0,
                                   .m_pattern = pattern,
                                   .m_updatedBy = caller.m_username.asString()});
            }

            // The subject's rules are replaced as one block where the first of them used to be.
            // Every order is renumbered densely afterwards, which keeps one global sequence and
            // leaves the other subjects in the order they had relative to each other.
            auto all = store.aclRules();
            ranges::sort(all, [](const auto& first, const auto& second)
                         { return first.m_order < second.m_order; });

            const auto isSubject = [&](const UserStore::AclRule& rule)
            {
                return rule.m_groupName == subject.c_str() && rule.m_pattern == pattern;
            };

            vector<UserStore::AclRule> result;
            size_t                     insertAt = all.size();
            for (const auto& rule: all)
            {
                if (isSubject(rule))
                {
                    if (insertAt == all.size())
                    {
                        insertAt = result.size();
                    }
                    continue;
                }
                result.push_back(rule);
            }

            result.insert(result.begin() + static_cast<std::ptrdiff_t>(insertAt), entries.begin(), entries.end());
            for (size_t index = 0; index < result.size(); ++index)
            {
                result[index].m_order = 2000000 + static_cast<int>(index);
            }
            store.replaceAclRules(result);

            for (const auto& rule: store.aclRules())
            {
                output.m_rules.push_back(describeRule(rule));
            }
        }
        else if (action == "set-policy")
        {
            if (input.m_default_deny.isNull())
            {
                throw Exception("A policy needs default_deny.");
            }
            store.setDefaultDeny(input.m_default_deny.asBool());
            output.m_default_deny = store.defaultDeny();
        }
        else if (action == "add")
        {
            const auto& incoming = input.m_rule;
            const auto  group = incoming.m_group.asString();
            const auto  ruleAction = incoming.m_action.asString();
            const auto  filter = incoming.m_filter.asString();
            if (group.empty())
            {
                throw Exception("A rule needs a group.");
            }
            if (ruleAction != "publish" && ruleAction != "subscribe")
            {
                throw Exception("A rule action is 'publish' or 'subscribe'.");
            }
            if (!validTopicFilter(filter))
            {
                throw Exception("'" + String(filter) + "' is not a valid MQTT topic filter.");
            }
            const bool deny = incoming.m_deny.asBool();
            const bool pattern = !incoming.m_pattern.isNull() && incoming.m_pattern.asBool();
            if (pattern && group != "*")
            {
                throw Exception("A pattern rule applies to all clients and is stored under '*'.");
            }
            // Order is the policy now: a rule added on its own goes after what is already there,
            // rather than into a deny/allow band that would silently reorder the subject's policy.
            int order = 0;
            for (const auto& existingRule: store.aclRules())
            {
                order = std::max(order, existingRule.m_order + 1);
            }
            store.addAclRule({.m_groupName = group,
                              .m_action = ruleAction,
                              .m_deny = deny,
                              .m_filter = filter,
                              .m_source = incoming.m_source.isNull() ? String("manual") : incoming.m_source.asString(),
                              .m_sourceRef = incoming.m_source_ref.asString(),
                              .m_order = order,
                              .m_pattern = pattern,
                              .m_updatedBy = caller.m_username.asString()});
            for (const auto& rule: store.aclRules())
            {
                output.m_rules.push_back(describeRule(rule));
            }
        }
        else if (action == "remove")
        {
            const auto id = input.m_rule_id.asInteger();
            if (id <= 0)
            {
                throw Exception("A rule id is required.");
            }
            store.removeAclRule(id);
            for (const auto& rule: store.aclRules())
            {
                output.m_rules.push_back(describeRule(rule));
            }
        }
        else if (action == "test")
        {
            const auto username = input.m_username.asString();
            const auto clientId = input.m_client_id.isNull() ? String() : input.m_client_id.asString();
            const auto topic = input.m_topic.asString();
            const auto aclAction = input.m_acl_action.asString();
            if (topic.empty() || (aclAction != "publish" && aclAction != "subscribe"))
            {
                throw Exception("A test needs a topic and an action ('publish' or 'subscribe').");
            }

            vector<std::string> groups;
            if (username.empty())
            {
                groups.push_back("anonymous");
            }
            else
            {
                groups.push_back("user:" + std::string(username.c_str()));
                if (const auto user = store.findUser(username))
                {
                    for (const auto& group: store.groupsOfUser(user->m_id))
                    {
                        groups.push_back(group.m_name.c_str());
                    }
                }
            }

            // The same evaluator the broker uses, so "test" cannot answer something the publish
            // path would decide differently.
            std::string explanation;
            const auto  decision = AclRules::evaluate(store.aclRules(), groups, username.c_str(),
                                                      clientId.c_str(), topic.c_str(),
                                                      aclAction == "publish", store.defaultDeny(),
                                                      &explanation);
            output.m_decision = decision == AclRules::Decision::Allow ? "allow"
                : (decision == AclRules::Decision::Deny ? "deny" : "not_handled");
            output.m_explanation = explanation.empty() ? "no rule applies to this client" : explanation;
        }
        else if (action == "import-plan" || action == "import-apply")
        {
            const auto   format = input.m_format.asString();
            const string content = input.m_content.asString().c_str();
            if (format != "acl" && format != "dynsec")
            {
                throw Exception("Import format is 'acl' or 'dynsec'.");
            }
            if (string(content).empty())
            {
                throw Exception("The import has no content.");
            }

            vector<string>                 skipped;
            vector<PermissionsImport::Rule> imported;
            if (format == "acl")
            {
                imported = PermissionsImport::parseAcl(content, skipped);
            }
            else
            {
                imported = PermissionsImport::parseDynamicSecurity(content, skipped);
            }

            const auto existing = store.aclRules();
            auto       plan = PermissionsImport::plan(existing, imported);
            plan.m_skipped = std::move(skipped);

            const auto planJson = PermissionsImport::toJson(plan);
            output.m_plan = planJson.c_str();
            output.m_new_count = static_cast<int>(plan.m_new.size());
            output.m_unchanged_count = static_cast<int>(plan.m_unchanged.size());
            output.m_redundant_count = static_cast<int>(plan.m_redundant.size());
            output.m_conflict_count = static_cast<int>(plan.m_conflicts.size());
            output.m_default_deny = store.defaultDeny();

            if (action == "import-apply")
            {
                const auto asked = input.m_resolution.isNull() ? String() : input.m_resolution.asString();
                const auto resolution = asked.empty() ? String("reject") : asked;
                if (resolution != "reject" && resolution != "existing" && resolution != "imported" &&
                    resolution != "skip")
                {
                    throw Exception("A conflict is resolved with existing, imported, skip, or reject.");
                }
                if (!plan.m_conflicts.empty() && resolution == "reject")
                {
                    throw Exception("The import has " + std::to_string(plan.m_conflicts.size()) +
                                    " conflict(s); choose existing, imported or skip.");
                }
                auto result = PermissionsImport::apply(existing, plan, resolution.c_str());
                // One global sequence, not two numbering schemes meeting: the imported orders are
                // sorted into place and the table is renumbered, so a rule imported after a policy
                // edit cannot share an order with one the edit left behind.
                ranges::stable_sort(result, [](const auto& first, const auto& second)
                                    { return first.m_order < second.m_order; });
                for (size_t index = 0; index < result.size(); ++index)
                {
                    result[index].m_order = 2000000 + static_cast<int>(index);
                }
                store.replaceAclRules(result);
                // A source with rules is a broker under ACL control: from now on a client the rules
                // know but do not cover is denied. An empty source changes nothing - locking the
                // broker or opening it on no evidence would both be worse than leaving it be.
                if (!imported.empty())
                {
                    store.setDefaultDeny(true);
                }
                output.m_default_deny = store.defaultDeny();
                output.m_rules.clear();
                for (const auto& rule: store.aclRules())
                {
                    output.m_rules.push_back(describeRule(rule));
                }
            }
        }
        else
        {
            throw Exception("Unknown permissions action '" + String(action) + "'.");
        }

        // A rule change is read by the broker on the publish path, so it has to be reloaded; a
        // "test" only asks a question and a "list" changes nothing.
        if (action == "add" || action == "remove" || action == "import-apply" ||
            action == "set-policy" || action == "replace-policy")
        {
            if (const auto runningServer = server())
            {
                runningServer->reloadAclRules();
            }
        }
        if (action != "list" && action != "test")
        {
            if (const auto runningServer = server())
            {
                runningServer->accountsChanged();
                if (const auto cluster = runningServer->cluster())
                {
                    cluster->notifyAccountsChanged();
                }
            }
        }
        if (mutating)
        {
            auditEvent(caller.m_username, "permissions." + action, auditTarget, authentication);
        }
        output.m_result.m_success = true;
    }
    catch (const sptk::HTTPException&) { throw; }
    catch (const Exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.message();
    }
    catch (const std::exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.what();
    }
}

void ControlService::MosquittoImportControl(const CMosquittoImportControl& input,
                                           CMosquittoImportControlResponse& output,
                                           HttpAuthentication* authentication)
{
    try
    {
        std::set<std::string> permissions;
        CUser caller;
        authenticate(authentication, caller, permissions);
        requirePermission(caller, permissions, "MosquittoImportControl",
                          admin_permissions::manage_users, authentication);

        const auto action = input.m_action.asString();
        const bool mutating = action == "apply";
        if (mutating)
        {
            auditPrepare();
        }

        const auto settings = getSettings();
        const auto storePointer = settings->userManager().store();
        if (!storePointer)
        {
            throw Exception("Importing accounts and rules needs the accounts database, and it is not configured.");
        }
        // The store the accounts actually live in, not merely the configured pool: the two are the
        // same in a running broker, and using the manager's own copy keeps an import and the
        // accounts it is checked against from ever being two different databases.
        UserStore& store = *storePointer;
        store.createSchema();

        const auto contentOf = [](const WSString& element)
        {
            return element.isNull() ? string() : string(element.asString().c_str());
        };
        const auto passwordContent = contentOf(input.m_password_content);
        const auto aclContent = contentOf(input.m_acl_content);
        const auto aclFormat = input.m_acl_format.isNull() ? String("acl") : input.m_acl_format.asString();
        if (aclFormat != "acl" && aclFormat != "dynsec")
        {
            throw Exception("The ACL format is 'acl' or 'dynsec'.");
        }

        const auto hasPassword = !passwordContent.empty();
        const auto hasAcl = !aclContent.empty();
        if (!hasPassword && !hasAcl)
        {
            throw Exception("Nothing to import: no password file and no ACL file.");
        }

        PasswordImport::Plan passwordPlan;
        if (hasPassword)
        {
            set<std::string> existing;
            for (const auto& account: settings->userManager().getUsers("", false))
            {
                existing.insert(account.m_username.asString().c_str());
            }
            passwordPlan = PasswordImport::plan(PasswordImport::parse(passwordContent), existing);
        }
        const auto passwordJson = PasswordImport::toJson(passwordPlan);

        PermissionsImport::Plan aclPlan;
        vector<PermissionsImport::Rule> importedRules;
        if (hasAcl)
        {
            vector<string> skipped;
            importedRules = aclFormat == "acl"
                ? PermissionsImport::parseAcl(aclContent, skipped)
                : PermissionsImport::parseDynamicSecurity(aclContent, skipped);
            aclPlan = PermissionsImport::plan(store.aclRules(), importedRules);
            aclPlan.m_skipped = std::move(skipped);
        }
        const auto aclJson = PermissionsImport::toJson(aclPlan);

        output.m_password_plan = passwordJson.c_str();
        if (hasAcl)
        {
            output.m_acl_plan = aclJson.c_str();
        }
        output.m_new_accounts = static_cast<int>(passwordPlan.m_new.size());
        output.m_existing_accounts = static_cast<int>(passwordPlan.m_existing.size());
        output.m_unsupported_accounts = static_cast<int>(passwordPlan.m_unsupported.size());
        output.m_invalid_accounts = static_cast<int>(passwordPlan.m_invalid.size());
        output.m_new_rules = static_cast<int>(aclPlan.m_new.size());
        output.m_conflicts = static_cast<int>(aclPlan.m_conflicts.size());
        output.m_default_deny = store.defaultDeny();

        if (input.m_action.asString() == "apply")
        {
            const auto asked = input.m_resolution.isNull() ? String() : input.m_resolution.asString();
            const auto resolution = asked.empty() ? String("reject") : asked;
            if (resolution != "reject" && resolution != "existing" && resolution != "imported" &&
                resolution != "skip")
            {
                throw Exception("A conflict is resolved with existing, imported, skip, or reject.");
            }
            if (hasAcl && !aclPlan.m_conflicts.empty() && resolution == "reject")
            {
                throw Exception("The import has " + std::to_string(aclPlan.m_conflicts.size()) +
                                " conflict(s); choose existing, imported or skip.");
            }

            vector<UserStore::ImportAccount> accounts;
            for (const auto& entry: passwordPlan.m_new)
            {
                accounts.push_back({.m_username = entry.m_username.c_str(),
                                    .m_password = entry.m_plaintext
                                        ? PasswordHash::hash(entry.m_verifier,
                                                             settings->userManager().passwordIterations())
                                        : String(entry.m_verifier.c_str()),
                                    .m_enabled = true});
            }

            const auto replaceRules = hasAcl && !importedRules.empty();
            const auto rules = replaceRules
                ? PermissionsImport::apply(store.aclRules(), aclPlan, resolution.c_str())
                : vector<UserStore::AclRule> {};

            // One transaction: either the accounts and the rules both arrive, or neither does.
            store.importAccountsAndRules(accounts, rules, replaceRules, replaceRules, true);

            settings->userManager().reload();
            if (const auto runningServer = server())
            {
                runningServer->reloadAclRules();
                runningServer->accountsChanged();
                if (const auto cluster = runningServer->cluster())
                {
                    cluster->notifyAccountsChanged();
                }
            }
            output.m_default_deny = store.defaultDeny();
        }

        if (mutating)
        {
            auditEvent(caller.m_username, "mosquitto_import.apply", "mosquitto import", authentication);
        }

        output.m_result.m_success = true;
    }
    catch (const sptk::HTTPException&) { throw; }
    catch (const Exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.message();
    }
    catch (const std::exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.what();
    }
}

void ControlService::PersistenceControl(const CPersistenceControl& input, CPersistenceControlResponse& output, HttpAuthentication* authentication)
{
    try
    {
        std::set<std::string> permissions;
        CUser user;
        authenticate(authentication, user, permissions);
        const auto action = input.m_action.asString();
        requirePermission(user, permissions, "PersistenceControl",
                          action == "get" ? admin_permissions::read_state
                                          : admin_permissions::edit_config,
                          authentication);
        const auto settings = getSettings();
        const bool mutating = action == "set" || action == "apply";
        if (mutating)
        {
            auditPrepare();
        }
        const auto [pending, statusMessage] = settings->nodeSettingsStatus();
        if (action == "apply")
        {
            if (pending) throw Exception("Another configuration update is already pending.");
            CPersistence desired(input.m_persistence);
            const auto effectiveUri = [](const CPersistence& persistence) -> String
            {
                if (!persistence.m_uri.isNull() && !persistence.m_uri.asString().empty())
                    return persistence.m_uri.asString();
                if (!persistence.m_redis_uri.isNull())
                    return persistence.m_redis_uri.asString();
                return {};
            };
            const String storedUri = effectiveUri(settings->m_persistence);
            const bool inputHasNewUri = !desired.m_uri.isNull() && !desired.m_uri.asString().empty();
            const bool inputHasOldUri = !desired.m_redis_uri.isNull() && !desired.m_redis_uri.asString().empty();
            const String inputNewUri(inputHasNewUri ? desired.m_uri.asString() : String());
            const String inputOldUri(inputHasOldUri ? desired.m_redis_uri.asString() : String());
            if (inputHasNewUri && inputHasOldUri && inputNewUri != inputOldUri &&
                inputNewUri != storedUri && inputOldUri != storedUri)
            {
                throw invalid_argument("The request names both 'persistence.uri' and 'persistence.redis_uri' "
                                       "with different values; keep only one storage URI.");
            }
            String requestedUri;
            if (inputHasNewUri && !inputHasOldUri)
            {
                requestedUri = inputNewUri;
            }
            else if (inputHasOldUri && !inputHasNewUri)
            {
                requestedUri = inputOldUri;
            }
            else if (inputHasNewUri && inputNewUri != storedUri)
            {
                requestedUri = inputNewUri;
            }
            else if (inputHasOldUri)
            {
                requestedUri = inputOldUri;
            }
            else
            {
                requestedUri = inputNewUri;
            }
            const String restoredUri = UriSecret::restored(String(requestedUri), String(storedUri));
            desired.m_uri = restoredUri;
            desired.m_redis_uri = restoredUri;
            Settings::validateDurablePersistence(desired);
            const auto facade = redisStorage();
            const String desiredUri(desired.m_redis_uri.asString());
            string scheme;
            if (const auto separator = desiredUri.find("://"); separator != String::npos)
            {
                scheme = desiredUri.substr(0, separator);
                transform(scheme.begin(), scheme.end(), scheme.begin(),
                          [](const unsigned char c) { return static_cast<char>(tolower(c)); });
            }
            const bool redisStorage = scheme == "redis" || scheme == "rediss";
            if (desired.m_enabled.asBool())
            {
                if (desiredUri.empty())
                {
                    throw Exception("Persistence database URI is required while persistence is enabled.");
                }
                if (!desired.m_ack_after_store.asBool() && desired.m_max_queued_writes.asInteger() <= 0)
                    throw Exception("Persistent mode requires max_queued_writes above zero for the 10 ms write-behind path.");
                if (desired.m_ack_after_store.asBool() &&
                    (desired.m_clean_start.asBool() || desired.m_max_queued_writes.asInteger() != 0))
                    throw Exception("Durable mode requires clean_start=false and max_queued_writes=0.");
                if (redisStorage)
                {
                    const auto currentRedis = facade->readAofSettings(URL(desiredUri));
                    facade->validateAofWritable(URL(desiredUri), currentRedis);
                }
            }
            if (desired.m_ack_after_store.asBool())
            {
                if (settings->m_cluster.m_enabled.asBool())
                    throw Exception("Durable mode is available only on a standalone broker.");
                if (ranges::any_of(settings->m_bridges, [](const auto& bridge) { return bridge.m_enabled.asBool(); }))
                    throw Exception("Durable mode does not support enabled bridges.");
            }

            if (m_controller->isServing())
            {
                const CPersistence previous(settings->m_persistence);
                settings->nodeSettingsStatus(true, "Persistence update queued; MQTT will restart.");
                try
                {
                    OSService::queueNodeTask(settings->nodeIdentity(), settings->userDatabaseUri(),
                        [settings, desired, previous, facade, redisStorage](IServerController& controller)
                        {
                            RedisStorage::AofSettings previousRedis;
                            bool redisModeChanged = false;
                            try
                            {
                                controller.stopServing();
                                if (desired.m_enabled.asBool() && redisStorage)
                                {
                                    previousRedis = facade->configureAof(URL(desired.m_redis_uri.asString()), desired.m_ack_after_store.asBool());
                                    redisModeChanged = true;
                                }
                                settings->persistenceControl("set", desired);
                                settings->loadConfiguration(settings->configurationPath());
                                string reason;
                                if (!controller.startServing(reason, false)) throw Exception(reason);
                                settings->nodeSettingsStatus(false, "Persistence mode applied. MQTT restarted; stored sessions were preserved.");
                            }
                            catch (const std::exception& error)
                            {
                                controller.stopServing();
                                string message = "Persistence mode was not applied: " + string(error.what());
                                bool recoveryReady = true;
                                if (redisModeChanged)
                                {
                                    try { facade->restoreAof(URL(desired.m_redis_uri.asString()), previousRedis); }
                                    catch (const std::exception& recovery)
                                    {
                                        recoveryReady = false;
                                        message += " Redis AOF rollback failed: ";
                                        message += recovery.what();
                                    }
                                }
                                try
                                {
                                    settings->persistenceControl("set", previous);
                                    settings->loadConfiguration(settings->configurationPath());
                                    if (recoveryReady)
                                    {
                                        string reason;
                                        if (controller.startServing(reason, false))
                                            message += " Previous persistence settings were restored and MQTT restarted.";
                                        else
                                            message += " Previous settings were restored, but MQTT could not restart: " + reason;
                                    }
                                    else
                                        message += " Previous XMQ settings were restored; MQTT remains stopped because Redis mode could not be restored safely.";
                                }
                                catch (const std::exception& recovery)
                                {
                                    message += " Recovery failed: ";
                                    message += recovery.what();
                                }
                                settings->nodeSettingsStatus(false, message);
                            }
                        });
                }
                catch (...)
                {
                    settings->nodeSettingsStatus(false, "Persistence update could not be queued.");
                    throw;
                }
                output.m_persistence = settings->persistenceControl("get", CPersistence{});
                output.m_pending = true;
                output.m_message = "Persistence update queued; MQTT will restart.";
            }
            else
            {
                const CPersistence previous(settings->m_persistence);
                RedisStorage::AofSettings previousRedis;
                bool redisModeChanged = false;
                try
                {
                    if (desired.m_enabled.asBool() && redisStorage)
                    {
                        previousRedis = facade->configureAof(URL(desired.m_redis_uri.asString()), desired.m_ack_after_store.asBool());
                        redisModeChanged = true;
                    }
                    settings->persistenceControl("set", desired);
                }
                catch (const std::exception& error)
                {
                    string message = error.what();
                    if (redisModeChanged)
                    {
                        try { facade->restoreAof(URL(desired.m_redis_uri.asString()), previousRedis); }
                        catch (const std::exception& recovery) { message += "; Redis rollback failed: "; message += recovery.what(); }
                    }
                    try
                    {
                        settings->persistenceControl("set", previous);
                        settings->loadConfiguration(settings->configurationPath());
                    }
                    catch (const std::exception& recovery) { message += "; XMQ settings rollback failed: "; message += recovery.what(); }
                    throw Exception(message);
                }
                output.m_persistence = settings->persistenceControl("get", CPersistence{});
                output.m_pending = false;
                output.m_message = "Persistence settings saved; start MQTT to apply them.";
            }
        }
        else if (action == "set")
        {
            Settings::validateDurablePersistence(input.m_persistence);
            if (m_controller->isServing() &&
                (settings->m_persistence.m_ack_after_store.asBool() || input.m_persistence.m_ack_after_store.asBool()))
            {
                throw Exception("Use the apply action to change durable mode; it stops and restarts MQTT safely.");
            }
            output.m_persistence = settings->persistenceControl("set", input.m_persistence);
            output.m_pending = pending;
            output.m_message = statusMessage;
        }
        else
        {
            output.m_persistence = settings->persistenceControl(action, input.m_persistence);
            output.m_pending = pending;
            output.m_message = statusMessage;
        }
        if (mutating)
        {
            auditEvent(user.m_username, "persistence." + action, "persistence", authentication);
        }
        output.m_result.m_success = true;
    }
    catch (const sptk::HTTPException&) { throw; }
    catch (const Exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.message();
    }
    catch (const std::exception& e)
    {
        // Backstop: anything thrown here that is not an sptk::Exception would otherwise escape
        // the handler and leave the caller waiting for a response that never comes, rather than
        // showing the reason.
        output.m_result.m_success = false;
        output.m_result.m_description = e.what();
    }
}

namespace {
/**
 * @brief What the database holds of a node, as the screen takes it.
 * @param row               The node's row.
 * @param member            Receives the name, the address, the stored state and the error.
 */
void fillClusterMember(const ClusterStore::Node& row, CClusterMember& member)
{
    member.m_node_id = row.m_nodeId;
    member.m_name = row.m_name;
    member.m_host_port = row.m_hostPort;
    member.m_state = row.m_state;
    member.m_last_error = row.m_lastError;
    member.m_certificate = row.m_certificate;
}

/// The store the cluster's settings live in, required to be one a cluster can use.
shared_ptr<ClusterStore> requireClusterStore(const shared_ptr<Settings>& settings)
{
    const auto store = settings->clusterStore();
    if (!store || !store->isClusterDatabase())
    {
        throw Exception("The cluster's configuration is kept in a PostgreSQL or MySQL database shared by "
                        "the nodes; this node's accounts are in a database that cannot be one.");
    }
    store->createSchema();
    return store;
}
} // namespace

void ControlService::ClusterControl(const CClusterControl& input, CClusterControlResponse& output, HttpAuthentication* authentication)
{
    try
    {
        std::set<std::string> permissions;
        CUser user;
        authenticate(authentication, user, permissions);
        const String action = input.m_action.asString();
        requirePermission(user, permissions, "ClusterControl",
                          action == "get" ? admin_permissions::read_state
                                          : admin_permissions::manage_cluster,
                          authentication);
        const bool mutating = action != "get";
        if (mutating)
        {
            auditPrepare();
        }
        if (action == "get")
        {
            reportClusterState(output);
        }
        else if (action == "enable")
        {
            enableClusterMode(input, output);
        }
        else if (action == "start")
        {
            const auto settings = getSettings();
            const auto store = requireClusterStore(settings);
            const auto row = store->node(input.m_node.m_node_id.asString());
            if (!row || row->m_state == "Removed" || row->m_state == "Retired" || row->m_clusterEnabled)
            {
                throw Exception("Select an active Standalone node to start a cluster.");
            }
            if (row->m_nodeId == settings->nodeIdentity())
            {
                if (!redisStorage()->snapshotAt(URL(row->m_redisUri), chrono::milliseconds(0)).m_members.empty())
                {
                    throw Exception("This storage already has cluster members. Restore an Offline member using its Dashboard, or force remove an unrecoverable member first.");
                }
                CClusterControl enable;
                enable.m_redis_uri = row->m_redisUri;
                enable.m_database_uri = settings->userDatabaseUri();
                enableClusterMode(enable, output);
            }
            else
            {
                const auto result = requireServer().getCluster()->sendNodeAction(
                    row->m_hostPort, row->m_name, row->m_nodeId, "start");
                if (!result.m_success) throw Exception(result.m_error);
                reportClusterState(output);
            }
        }
        else if (action == "disable" || action == "retire")
        {
            const auto targetId = input.m_node.m_node_id.asString();
            if (!targetId.empty() && targetId != getSettings()->nodeIdentity())
            {
                const auto store = requireClusterStore(getSettings());
                const auto row = store->node(targetId);
                if (!row || row->m_state == "Removed" || row->m_state == "Retired")
                {
                    throw Exception("Select an active node configuration in this database.");
                }
                const auto result = requireServer().getCluster()->sendNodeAction(
                    row->m_hostPort, row->m_name, row->m_nodeId, action);
                if (!result.m_success) throw Exception(result.m_error);
            }
            else
            {
                // Lifecycle changes belong to the service loop. Stopping here races its
                // isStopped() check, which can destroy the Server while this HTTP thread
                // is still draining it. Use the same queue as selected remote nodes.
                const auto settings = getSettings();
                if (action == "disable")
                {
                    (void)requireServer();
                    if (!settings->m_cluster.m_enabled.asBool())
                    {
                        throw Exception("This node is already Standalone.");
                    }
                }
                else if (settings->m_cluster.m_enabled.asBool())
                {
                    throw Exception("Leave the cluster before retiring this configuration.");
                }
                OSService::queueNodeAction(settings->nodeIdentity(), settings->userDatabaseUri(), action);
            }
            reportClusterState(output);
        }
        else if (action == "remove")
        {
            removeClusterNode(input, output);
        }
        else if (action == "join")
        {
            joinClusterNode(input, output);
        }
        else
        {
            throw Exception("Unknown ClusterControl action '" + action + "'.");
        }

        if (mutating)
        {
            std::string target = "this node";
            if (!input.m_node.isNull())
            {
                if (const auto id = input.m_node.m_node_id.asString(); !id.empty())
                {
                    target = std::string(id.c_str());
                }
                else if (const auto name = input.m_node.m_name.asString(); !name.empty())
                {
                    target = std::string(name.c_str());
                }
            }
            auditEvent(user.m_username, "cluster." + std::string(action.c_str()), target, authentication);
        }

        output.m_result.m_success = true;
    }
    catch (const sptk::HTTPException&) { throw; }
    catch (const Exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.message();
    }
    catch (const std::exception& e)
    {
        // Backstop: anything thrown here that is not an sptk::Exception would otherwise escape
        // the handler and leave the caller waiting for a response that never comes.
        output.m_result.m_success = false;
        output.m_result.m_description = e.what();
    }
}

void ControlService::applyLocalClusterAction(const String& action)
{
    if (action == "reload")
    {
        m_controller->stopServing();
        const auto settings = getSettings();
        try
        {
            settings->loadConfiguration(settings->configurationPath());
        }
        catch (const exception& error)
        {
            const String failure = error.what();
            if (settings->rollbackPendingAccept(failure).empty())
            {
                settings->loadConfiguration(settings->configurationPath());
                string recovery;
                m_controller->startServing(recovery);
            }
            throw Exception(failure);
        }
        string reason;
        if (!m_controller->startServing(reason)) throw Exception(reason);
    }
    else if (action == "disable")
    {
        // The node leaves the cluster, its sessions written under its own GUID from here on
        // so that it stays on the storage it knows and names nothing the cluster uses.
        const auto saved = getSettings()->keepLastGoodConfiguration();
        if (!saved.empty()) throw Exception(saved);
        auto& runningServer = requireServer();
        // Handoff and drain while cluster links and delivery still exist. Keep the Server
        // object until leave is confirmed, so its coordinator can remove the membership.
        runningServer.stopServer();
        runningServer.getCluster()->detachCluster();
        const auto guid = runningServer.getCluster()->nodeId();
        runningServer.getStorage()->setSessionNamespace(guid + ":");

        const auto error = getSettings()->applyClusterDisable();
        if (!error.empty())
        {
            if (getSettings()->rollbackPendingAccept(error).empty())
            {
                applyLocalClusterAction("reload");
            }
            throw Exception(error);
        }

        applyLocalClusterAction("reload");
    }
    else if (action == "retire")
    {
        const auto settings = getSettings();
        if (settings->m_cluster.m_enabled.asBool())
        {
            throw Exception("Leave the cluster before retiring this configuration.");
        }
        const auto store = requireClusterStore(settings);
        auto row = store->node(settings->nodeIdentity());
        if (!row)
        {
            throw Exception("This node has no configuration in this database.");
        }
        m_controller->stopServing();
        row->m_state = "Retired";
        row->m_clusterEnabled = false;
        store->updateNode(*row);
        // Refresh the cached error: Start must not reuse a retired in-memory configuration.
        settings->loadConfiguration(settings->configurationPath());
    }
    else
    {
        throw Exception("Unsupported local node action.");
    }
}

void ControlService::reportClusterState(CClusterControlResponse& output) const
{
    const auto& settings = getSettings();
    const auto  store = settings->clusterStore();
    const bool  onClusterDatabase = store && store->isClusterDatabase();
    vector<ClusterStore::Node> storedNodes;

    output.m_on_cluster_database = onClusterDatabase;
    output.m_enabled = !settings->m_cluster.m_enabled.isNull() && settings->m_cluster.m_enabled.asBool();
    // The passwords go no further than this process: the interface shows the masked URIs, and
    // enableClusterMode puts the recorded password back when a masked one comes in unchanged.
    output.m_redis_uri = UriSecret::hidden(settings->m_persistence.m_redis_uri.asString());
    output.m_database_uri = UriSecret::hidden(settings->userDatabaseUri());

    // This node's own row from the database, or the node itself when there is no row to hold it:
    // the settings say what the node started with, and the row is what the next start reads.
    const auto nodeId = settings->nodeIdentity();
    if (onClusterDatabase)
    {
        if (const auto row = store->node(nodeId))
        {
            fillClusterMember(*row, output.m_this_node);
        }
        else
        {
            output.m_this_node.m_name = settings->m_cluster.m_this_node.m_node_name.asString();
            output.m_this_node.m_host_port = settings->m_cluster.m_this_node.m_host_port.asString();
            output.m_this_node.m_state = "Standalone";
        }

        output.m_nodes.clear();
        storedNodes = store->nodes();
        for (const auto& row: storedNodes)
        {
            CClusterMember member;
            fillClusterMember(row, member);
            member.m_is_this_node = row.m_nodeId == nodeId;
            output.m_nodes.push_back(member);
        }
    }
    else
    {
        // No shared database, so no rows: the node is itself, standalone.
        output.m_this_node.m_name = settings->m_cluster.m_this_node.m_node_name.asString();
        output.m_this_node.m_host_port = settings->m_cluster.m_this_node.m_host_port.asString();
        output.m_this_node.m_state = "Standalone";
    }
    output.m_this_node.m_node_id = nodeId;
    output.m_this_node.m_is_this_node = true;

    // Membership belongs to storage, not to this process's participation. A Standalone node
    // must still show the remaining members, and rows may reference different Redis databases.
    map<string, optional<cluster::Coordinator::Snapshot>> snapshots;
    const auto snapshotFor = [&](const String& uri) -> const cluster::Coordinator::Snapshot*
    {
        if (uri.empty())
        {
            return nullptr;
        }
        const string key(uri.c_str());
        const auto [position, inserted] = snapshots.try_emplace(key);
        if (inserted)
        {
            try
            {
                position->second = redisStorage()->snapshotAt(URL(uri), chrono::milliseconds(1000));
            }
            catch (const Exception&)
            {
                // Unknown is distinct from an empty membership list.
            }
        }
        return position->second ? &*position->second : nullptr;
    };
    const auto                           runningCluster = [this]() -> cluster::SCluster
    {
        const auto* runningServer = server();
        return runningServer ? runningServer->getCluster() : nullptr;
    }();

    output.m_coordinator = "";
    output.m_cluster_state = "unknown";
    output.m_cluster_members.clear();
    if (const auto* view = snapshotFor(settings->m_persistence.m_redis_uri.asString()))
    {
        output.m_coordinator = view->m_coordinatorName;
        const bool live = ranges::any_of(view->m_members, [](const auto& member) { return member.m_alive; });
        output.m_cluster_state = view->m_members.empty() ? "empty" : live ? "active" : "offline";
        for (const auto& member: view->m_members)
        {
            CClusterMember node;
            node.m_node_id = member.m_nodeId;
            node.m_name = member.m_name;
            node.m_host_port = member.m_hostPort;
            node.m_state = member.m_alive ? "Clustered" : "Offline";
            node.m_is_alive = member.m_alive;
            node.m_is_this_node = member.m_nodeId == nodeId;
            output.m_cluster_members.push_back(node);
        }
    }

    // The computed states, over the stored ones: Clustered and Offline come from the storage and
    // are never written anywhere.
    const auto computedState = [&](CClusterMember& node)
    {
        const String name = node.m_name.asString();
        const auto stored = ranges::find_if(storedNodes, [&](const auto& row)
        {
            return row.m_nodeId == node.m_node_id.asString();
        });
        const auto uri = stored != storedNodes.end() ? stored->m_redisUri : settings->m_persistence.m_redis_uri.asString();
        const auto* view = snapshotFor(uri);
        node.m_is_alive = false;
        node.m_is_coordinator = false;
        // A node that is not cluster-enabled may still appear in Redis from a prior
        // cluster incarnation; stored state is authoritative.
        const auto isClusterNode = stored != storedNodes.end() && stored->m_clusterEnabled;
        if (view && isClusterNode)
        {
            const auto member = ranges::find_if(view->m_members, [&](const auto& candidate)
            {
                return candidate.m_nodeId == node.m_node_id.asString();
            });
            if (member != view->m_members.end())
            {
                node.m_is_alive = member->m_alive;
                node.m_state = member->m_alive ? "Clustered" : "Offline";
                node.m_is_coordinator = !view->m_coordinatorName.empty() && name == view->m_coordinatorName;
            }
        }
        else if (!uri.empty() && stored != storedNodes.end() && stored->m_clusterEnabled)
        {
            node.m_state = "Unknown";
        }
        if (runningCluster && view)
        {
            // The number of nodes connected to this one. The cluster is a full mesh of its alive
            // members, so a remote node is connected to all of them; this node's own connections
            // are known exactly from its links.
            const int aliveMembers = static_cast<int>(ranges::count_if(view->m_members,
                                                                       [](const auto& member) { return member.m_alive; }));
            node.m_links = node.m_node_id.asString() == nodeId
                ? static_cast<int>(runningCluster->connectedPeerCount())
                : aliveMembers > 1 ? aliveMembers - 1 : 0;
        }
    };

    for (size_t index = 0; index < output.m_nodes.size(); ++index)
    {
        computedState(output.m_nodes[index]);
    }
    computedState(output.m_this_node);
}

void ControlService::enableClusterMode(const CClusterControl& input, CClusterControlResponse& output) const
{
    const auto& settings = getSettings();
    // The interface is sent the masked URIs; when one comes back unchanged, its mask means
    // "the password is unchanged" and the recorded one is put back. A real password in the
    // request is taken as given - including an empty one, which clears the recorded password.
    const auto  redisUri = UriSecret::restored(input.m_redis_uri.asString(),
                                               settings->m_persistence.m_redis_uri.asString());
    if (redisUri.empty())
    {
        throw Exception("Name the storage the cluster will keep its state in.");
    }

    // The accounts database the cluster shares. Written into the node's own configuration - the
    // bootstrap file keeps the SQL URI and the GUI port, and everything else comes from the
    // database - so it is required here, and required to be one a cluster can use: SQLite is a
    // file on one machine.
    const auto databaseUri = UriSecret::restored(input.m_database_uri.asString(),
                                                 settings->userDatabaseUri());
    if (databaseUri.empty())
    {
        throw Exception("Name the accounts database every node of the cluster will share "
                        "(PostgreSQL or MySQL).");
    }
    {
        DatabaseConnectionPool pool(databaseUri, 1);
        const AutoDatabaseConnection connection(pool);
        Query probe(connection.connection(), "SELECT 1");
        probe.open();
        probe.close();

        ClusterStore store(make_shared<DatabaseConnectionPool>(databaseUri, 1));
        if (!store.isClusterDatabase())
        {
            throw Exception("The accounts database of a cluster is a PostgreSQL or MySQL database shared "
                            "by the nodes; SQLite is one machine's file, and a cluster's configuration "
                            "cannot live in one.");
        }
    }

    // Required before anything is written: the node becomes the first member of the cluster on
    // this storage; use Join cluster for a storage that already holds a cluster.
    // A node pointed at another cluster's storage would go on serving on that cluster's sessions.
    // Checked by connecting, so that something else listening on the port is caught too.
    {
        const auto membership = redisStorage()->membershipAt(URL(redisUri), settings->nodeIdentity());

        if (membership == 0)
        {
            const auto snapshot = redisStorage()->snapshotAt(URL(redisUri), chrono::milliseconds(0));
            if (!snapshot.m_members.empty() && ranges::none_of(snapshot.m_members, [](const auto& member) { return member.m_alive; }))
            {
                String names;
                for (const auto& member: snapshot.m_members)
                {
                    if (!names.empty()) names += ", ";
                    names += member.m_name.empty() ? member.m_nodeId : member.m_name;
                }
                throw Exception("This storage still belongs to a cluster whose members are all Offline: " + names +
                    ". Start one of those members; on its Dashboard enable Cluster mode or start MQTT. "
                    "If a member cannot be restored after hardware or OS failure, isolate it and use Force remove node "
                    "on its row in Cluster Configuration. A new cluster can be started after all old members are removed.");
            }
            throw Exception("The storage " + UriSecret::hidden(redisUri) +
                            " belongs to a cluster, and this node is not one of its members. A cluster is joined "
                            "using Join cluster on the Cluster Configuration page.");
        }
    }

    const auto error = settings->applyClusterEnable(redisUri, databaseUri);
    if (!error.empty())
    {
        throw Exception(error);
    }

    // Recreate MQTT on the controller thread; its independent web listener remains available.
    OSService::queueNodeAction(settings->nodeIdentity(), settings->userDatabaseUri(), "reload");
    reportClusterState(output);
}

void ControlService::removeClusterNode(const CClusterControl& input, CClusterControlResponse& output) const
{
    const auto& settings = getSettings();
    const auto  store = requireClusterStore(settings);

    const String nodeId = input.m_node.m_node_id.asString();
    const String name = input.m_node.m_name.asString();
    const auto   row = !nodeId.empty() ? store->node(nodeId) : store->nodeByName(name);
    if (!row)
    {
        throw Exception("No such node in the cluster's configuration.");
    }

    if (row->m_nodeId == settings->nodeIdentity())
    {
        throw Exception("This is the node serving this interface. Take it out of the cluster from its own "
                        "dashboard, where the mode switches to Standalone.");
    }

    // Normal removal follows Leave. Forced removal fences an expired identity in Redis
    // before tombstoning SQL, retaining its sessions for subsequent recovery.
    String state = row->m_state;
    if (!row->m_redisUri.empty())
    {
        try
        {
            const auto snapshot = redisStorage()->snapshotAt(URL(row->m_redisUri), chrono::milliseconds(1000));
            for (const auto& member: snapshot.m_members)
            {
                if (member.m_nodeId == row->m_nodeId)
                {
                    state = member.m_alive ? "Clustered" : "Offline";
                    break;
                }
            }
        }
        catch (const Exception&)
        {
            if (row->m_clusterEnabled)
            {
                throw Exception("Cannot verify this node's membership while its storage is unreachable. "
                                "The configuration was not removed.");
            }
        }
    }
    if ((state == "Clustered" || state == "Offline") && !input.m_force.asBool())
    {
        throw Exception("Node '" + row->m_name + "' is a member of the cluster. Take it out of the cluster "
                        "from its own dashboard (the mode switch to Standalone), then remove its row from here.");
    }

    if (input.m_force.asBool() && !row->m_redisUri.empty())
    {
        if (!redisStorage()->removeOfflineMemberAt(URL(row->m_redisUri), row->m_nodeId, chrono::milliseconds(1000)))
        {
            throw Exception("This node still holds a live cluster lease. Use Leave cluster or stop the failed node and wait for its lease to expire before Force remove.");
        }
    }

    if (row->m_state != "Retired" && !input.m_force.asBool())
    {
        throw Exception("This record holds a server configuration, even if the server is offline or "
                        "uses another database now. Retire it on that server first, or explicitly "
                        "force removal. Removing it prevents that server from restarting on this database.");
    }
    store->removeConfiguration(row->m_nodeId);
    reportClusterState(output);
}

void ControlService::joinClusterNode(const CClusterControl& input, CClusterControlResponse& output) const
{
    const auto& settings = getSettings();
    const auto  store = requireClusterStore(settings);

    const String nodeId = input.m_node.m_node_id.asString();
    const String name = input.m_node.m_name.asString();
    const auto   row = !nodeId.empty() ? store->node(nodeId) : store->nodeByName(name);
    if (!row)
    {
        throw Exception("Select the node to join: no such node in the cluster's configuration.");
    }

    if (row->m_state == "Removed" || row->m_state == "Retired" || row->m_clusterEnabled)
    {
        throw Exception("Select a Standalone node with an active configuration in this database.");
    }

    // When the local node is not itself in cluster mode, the request cannot name it as the
    // joining target — find an enabled cluster member that its storage reports as alive, and
    // present it: the receiving side validates the leader against the live membership.
    String leaderNodeId;
    String leaderRedisUri;
    if (!settings->m_cluster.m_enabled.asBool())
    {
        map<string, optional<cluster::Coordinator::Snapshot>> snapshots;
        for (const auto& n : store->nodes())
        {
            if (!n.m_clusterEnabled || n.m_state == "Removed" || n.m_state == "Retired" ||
                n.m_redisUri.empty())
            {
                continue;
            }
            const string key(n.m_redisUri.c_str());
            const auto [position, inserted] = snapshots.try_emplace(key);
            if (inserted)
            {
                try
                {
                    position->second = redisStorage()->snapshotAt(URL(n.m_redisUri), chrono::milliseconds(1000));
                }
                catch (const Exception&)
                {
                    // Unreachable storage: not the cluster this node joins.
                }
            }
            if (position->second && ranges::any_of(position->second->m_members, [&](const auto& member)
            {
                return member.m_nodeId == n.m_nodeId && member.m_alive;
            }))
            {
                leaderNodeId = n.m_nodeId;
                leaderRedisUri = n.m_redisUri;
                break;
            }
        }
        if (leaderNodeId.empty())
        {
            throw Exception("No live cluster member found in this database. "
                            "Enable Cluster mode on a node before joining others.");
        }
    }

    // Self-join: a Standalone node joins the cluster from its own page. The join request
    // a remote node would answer is applied here, with the same validation the receiving side
    // runs in Cluster::acceptSharedJoin.
    if (row->m_nodeId == settings->nodeIdentity())
    {
        const auto leader = store->node(leaderNodeId);
        if (!leader || leader->m_state == "Removed" || leader->m_state == "Retired")
        {
            throw Exception("The selected cluster does not match an enabled node in this shared database.");
        }
        const auto snapshot = [&]() -> optional<cluster::Coordinator::Snapshot>
        {
            return redisStorage()->snapshotAt(URL(leaderRedisUri), chrono::milliseconds(1000));
        }();
        if (!snapshot || snapshot->m_members.size() >= cluster::Coordinator::MaxMembers)
        {
            throw Exception(snapshot ? "The cluster already has the maximum number of members."
                                     : "The selected cluster's storage is unreachable.");
        }
        const auto error = settings->applyClusterJoin(leaderRedisUri, settings->userDatabaseUri());
        if (!error.empty())
        {
            throw Exception(error);
        }
        OSService::queueNodeAction(settings->nodeIdentity(), settings->userDatabaseUri(), "reload");
        reportClusterState(output);
        return;
    }

    // Shared-database joins authenticate with the configured cluster secret.
    const auto result = requireServer().getCluster()->sendNodeAction(row->m_hostPort, row->m_name,
                                                                    row->m_nodeId, "join", leaderNodeId);
    if (!result.m_success)
    {
        throw Exception(result.m_error);
    }

    reportClusterState(output);
}

namespace {
/**
 * @brief Move a file out of the way, keeping it beside its replacement.
 *
 * Nothing installed here is ever deleted outright: the file being replaced may be the only copy
 * of a certificate somebody paid for, and the mistake is usually noticed after the fact.
 *
 * @param file                  File about to be replaced.
 */
void keepPrevious(const filesystem::path& file)
{
    if (!filesystem::exists(file))
    {
        return;
    }

    auto backupPath = file;
    backupPath += ".old";
    filesystem::rename(file, backupPath);
}

/**
 * @brief Install one uploaded certificate or key, and report where it landed.
 *
 * Empty content means the interface didn't upload that file, so the installed one is kept and
 * its existing path returned. Removing a file is not something an untouched form field should do.
 *
 * @param certificatesDirectory Directory the certificates live in.
 * @param filename              File name to write.
 * @param content               File content, or empty to keep what is installed.
 * @param currentPath           Path currently recorded in the configuration.
 * @param isPrivateKey          True for a private key, which is left readable by its owner only.
 * @return path of the file to record in the configuration.
 */
string writeCertificate(const filesystem::path& certificatesDirectory, const string& filename,
                        const string&           content, const string&               currentPath, const bool isPrivateKey = false)
{
    const Buffer data(content);
    if (data.empty())
    {
        return currentPath;
    }

    const auto fullPath = certificatesDirectory / filename;
    keepPrevious(fullPath);
    data.saveToFile(fullPath);

    if (isPrivateKey)
    {
        // Done after writing rather than by creating the file with the right mode, because the
        // umask a service inherits is not something to rely on. A private key other accounts on
        // the machine can read is a private key in name only.
        error_code errorCode;
        filesystem::permissions(fullPath, filesystem::perms::owner_read | filesystem::perms::owner_write,
                                filesystem::perm_options::replace, errorCode);
    }

    return fullPath.string();
}

/**
 * @brief One file the interface uploaded, written beside its destination until the set is good.
 *
 * The bytes are staged rather than installed: a certificate that cannot be loaded must be
 * refused before it replaces the one that works, and before the configuration records it. An
 * empty staging path is a field the form did not carry.
 */
struct UploadedFile
{
    string m_finalPath;
    string m_stagedPath;
};

/**
 * @brief Write an upload beside its destination, with the same permissions the installed file gets.
 * @return the staged file, or an empty staging path when there was nothing to upload.
 */
UploadedFile stageUpload(const filesystem::path& finalPath, const string& content, const bool privateFile)
{
    UploadedFile file {finalPath.string(), {}};
    if (content.empty())
    {
        return file;
    }

    auto stagedPath = finalPath;
    stagedPath += ".new";
    Buffer(content).saveToFile(stagedPath);

    if (privateFile)
    {
        error_code errorCode;
        filesystem::permissions(stagedPath, filesystem::perms::owner_read | filesystem::perms::owner_write,
                                filesystem::perm_options::replace, errorCode);
    }
    file.m_stagedPath = stagedPath.string();
    return file;
}

/// The path a check reads: the upload when there is one, the installed file otherwise.
string effectivePath(const UploadedFile& uploaded, const string& installedPath)
{
    return uploaded.m_stagedPath.empty() ? installedPath : uploaded.m_stagedPath;
}

/// The path the configuration records after a successful install.
string recordedPath(const UploadedFile& uploaded, const string& currentPath)
{
    return uploaded.m_stagedPath.empty() ? currentPath : uploaded.m_finalPath;
}

/// Drop an upload that did not pass the check; an installed file is left untouched.
void discardUpload(const UploadedFile& uploaded)
{
    if (uploaded.m_stagedPath.empty())
    {
        return;
    }
    error_code errorCode;
    filesystem::remove(uploaded.m_stagedPath, errorCode);
}

/// Move an upload into place, keeping the file it replaces beside it.
void installUpload(const UploadedFile& uploaded)
{
    if (uploaded.m_stagedPath.empty())
    {
        return;
    }
    keepPrevious(uploaded.m_finalPath);
    filesystem::rename(uploaded.m_stagedPath, uploaded.m_finalPath);
}

/// Name the destination rather than the staging name in a problem line.
string describeUpload(string problem, const std::initializer_list<const UploadedFile*>& uploads)
{
    for (const auto* uploaded: uploads)
    {
        if (uploaded->m_stagedPath.empty())
        {
            continue;
        }
        if (const auto position = problem.find(uploaded->m_stagedPath); position != string::npos)
        {
            problem.replace(position, uploaded->m_stagedPath.size(), uploaded->m_finalPath);
        }
    }
    return "Server TLS material: " + problem;
}

/**
 * @brief The directory certificates are installed into, created if it is not there yet.
 * @return the directory.
 * @throws sptk::Exception when it cannot be created.
 */
filesystem::path certificatesDirectory()
{
    const auto directory(DirectoryNames::certsDirectory());
    if (!filesystem::exists(directory) && !filesystem::create_directories(directory))
    {
        throw Exception("Unable to create directory " + directory.string());
    }
    return directory;
}

/**
 * @brief Names the interface's own certificate is installed under.
 *
 * Its own names, rather than wherever certfile and keyfile happen to point: those may have been
 * aimed at the broker's pair, or at a certificate installed by hand and shared with something
 * else, and installing here must not write over either of them.
 *
 * @return certificate path and private key path.
 */
pair<filesystem::path, filesystem::path> webServiceKeyFiles()
{
    const auto directory = certificatesDirectory();
    return {directory / "webface.crt", directory / "webface.key"};
}

/**
 * @brief Report the certificate the interface is configured with.
 * @param settings              Server settings.
 * @param keys                  Receives the paths and what the certificate says about itself.
 */
void reportWebServiceKeys(const Settings& settings, CWebServiceKeys& keys)
{
    const auto certificateFile = settings.m_web_service.m_certfile.asString();
    keys.m_certfile = certificateFile;
    keys.m_keyfile = settings.m_web_service.m_keyfile.asString();

    // Read from the file every time rather than remembered: the interesting case is a certificate
    // replaced outside this interface, and a stored copy would describe the one that used to be
    // there.
    keys.m_description = SelfSignedCertificate::describe(filesystem::path(certificateFile.c_str()));
}

/**
 * @brief Record where the interface's certificate now lives.
 * @param settings              Server settings.
 * @param certificateFile       Installed certificate.
 * @param privateKeyFile        Installed private key.
 */
void recordWebServiceKeys(Settings&               settings, const filesystem::path& certificateFile,
                          const filesystem::path& privateKeyFile)
{
    CWebService webService;
    webService.m_certfile = certificateFile.string();
    webService.m_keyfile = privateKeyFile.string();

    // Only the two paths are set, and serviceControl leaves alone what it is not given, so the
    // port and the encryption setting keep their values.
    settings.serviceControl("set", webService);
}
} // namespace

void ControlService::SSLKeysControl(const CSSLKeysControl& input, CSSLKeysControlResponse& output, HttpAuthentication* authentication)
{
    try
    {
        std::set<std::string> permissions;
        CUser user;
        authenticate(authentication, user, permissions);
        requirePermission(user, permissions, "SSLKeysControl",
                          admin_permissions::edit_security, authentication);

        auto& settings = *getSettings();

        const auto action = input.m_action.asString();
        const bool mutating = action == "set" || action == "reissue" || action == "trust-peer" ||
                              action == "distrust-peer" || action == "psk-set" || action == "psk-remove";
        if (mutating)
        {
            auditPrepare();
        }

        if (action == "get")
        {
            output.m_keys = settings.sslKeysControl(input.m_action, input.m_keys);
        }
        else if (action == "reissue")
        {
            reissueWebServiceCertificate(output);
        }
        else if (action == "trust-peer")
        {
            trustPeerCertificate(input.m_peer);
        }
        else if (action == "distrust-peer")
        {
            distrustPeerCertificate(input.m_peer);
        }
        else if (action == "set" && !input.m_keys.isNull())
        {
            const auto keysDirectory = certificatesDirectory();

            // What the interface sends is file content; what the configuration holds, and what
            // loadSslKeys() reads at startup, are paths. So the uploads are staged beside the
            // paths they will take, the set is checked the way a start checks it, and only a set
            // that loads is installed and recorded. An upload that replaced the working
            // certificate and then failed to load would stop every TLS listener at the next
            // start, with the page that could fix it possibly among them.
            const auto currentKeys = settings.sslKeysControl("get", input.m_keys);
            const auto uploadedCA = stageUpload(keysDirectory / "ca.crt", input.m_keys.m_cafile.asString(), false);
            const auto uploadedKey = stageUpload(keysDirectory / "server.key", input.m_keys.m_keyfile.asString(), true);
            const auto uploadedCert =
                stageUpload(keysDirectory / "server.crt", input.m_keys.m_certfile.asString(), false);
            const auto uploadedCRL =
                stageUpload(keysDirectory / "clients.crl.pem", input.m_keys.m_crlfile.asString(), false);
            // Pre-shared keys: written like the others, and readable only by the broker's account,
            // because the file is the credential itself rather than a proof of one.
            const auto uploadedPsk = stageUpload(keysDirectory / "psk.conf", input.m_keys.m_psk_file.asString(), true);

            const auto discardAll = [&]
            {
                for (const auto* uploaded: {&uploadedCA, &uploadedKey, &uploadedCert, &uploadedCRL, &uploadedPsk})
                {
                    discardUpload(*uploaded);
                }
            };

            CSSLKeys uploadedKeys;
            uploadedKeys.m_cafile = effectivePath(uploadedCA, currentKeys.m_cafile.asString());
            uploadedKeys.m_keyfile = effectivePath(uploadedKey, currentKeys.m_keyfile.asString());
            uploadedKeys.m_certfile = effectivePath(uploadedCert, currentKeys.m_certfile.asString());
            uploadedKeys.m_crlfile = effectivePath(uploadedCRL, currentKeys.m_crlfile.asString());

            const auto problems = checkGlobalTlsMaterial(uploadedKeys);
            if (!problems.empty())
            {
                // One line per file and kind, naming where the file would have been installed.
                string description;
                for (const auto& problem: problems)
                {
                    description += describeUpload(problem, {&uploadedCA, &uploadedKey, &uploadedCert, &uploadedCRL}) + "\n";
                }
                discardAll();
                throw Exception(description);
            }

            installUpload(uploadedCA);
            installUpload(uploadedKey);
            installUpload(uploadedCert);
            installUpload(uploadedCRL);
            installUpload(uploadedPsk);

            const auto serverCAFileName = recordedPath(uploadedCA, currentKeys.m_cafile.asString());
            const auto serverKeyFileName = recordedPath(uploadedKey, currentKeys.m_keyfile.asString());
            const auto serverCertFileName = recordedPath(uploadedCert, currentKeys.m_certfile.asString());
            const auto crlFileName = recordedPath(uploadedCRL, currentKeys.m_crlfile.asString());
            const auto pskFileName = recordedPath(uploadedPsk, currentKeys.m_psk_file.asString());

            auto verifyDepth = input.m_keys.m_verify_depth.asInteger();
            auto verifyMode = verifyDepth ? SSL_VERIFY_PEER | SSL_VERIFY_CLIENT_ONCE : SSL_VERIFY_NONE;

            CSSLKeys storedKeys(input.m_keys);
            storedKeys.m_cafile = serverCAFileName;
            storedKeys.m_keyfile = serverKeyFileName;
            storedKeys.m_certfile = serverCertFileName;
            storedKeys.m_crlfile = crlFileName;
            storedKeys.m_psk_file = pskFileName;
            settings.sslKeysControl(input.m_action, storedKeys);
            const auto sslKeys = make_shared<SSLKeys>(serverKeyFileName.c_str(),
                                                      serverCertFileName, "",
                                                      serverCAFileName, verifyMode, verifyDepth,
                                                      pskFileName);
            if (const auto runningServer = server())
            {
                runningServer->setSSLKeys(sslKeys);
                // The floor belongs to the keys page, and it is applied here rather than only at
                // the next start: an operator who raises it expects the next handshake to honour
                // it, not the next restart.
                runningServer->applyTlsFloor(storedKeys.m_tls_version.asString());
            }
        }

        // Pre-shared keys in the shared table: one row per device for the whole cluster, so a
        // sensor is added once instead of being copied into a file on every node. The key is
        // supplied and never reported back - the page shows which devices are admitted, not their
        // secrets.
        if (action == "psk-set" || action == "psk-remove")
        {
            const auto pool = settings.accountsPool();
            if (!pool)
            {
                throw Exception("This node has no accounts database, so there is no shared table to keep pre-shared keys in");
            }

            ClusterStore store(pool);
            const auto&  identity = input.m_psk_identity;
            if (identity.isNull() || identity.m_identity.asString().empty())
            {
                throw Exception("No pre-shared key identity was given");
            }

            if (action == "psk-remove")
            {
                store.removePskIdentity(identity.m_identity.asString());
            }
            else
            {
                ClusterStore::PskIdentity key;
                key.m_identity = identity.m_identity.asString();
                key.m_keyHex = input.m_psk_key.asString();
                key.m_enabled = identity.m_enabled.isNull() || identity.m_enabled.asBool();
                if (key.m_keyHex.empty())
                {
                    throw Exception("No pre-shared key was given for '" + key.m_identity + "'");
                }
                store.setPskIdentity(key);
            }

            // Applied here at once, for the node the change was made on, and announced to the
            // others: each of them reads the table itself, so the message can only be an invitation
            // to look. A node that is away hears nothing, which is why attaching a link reloads.
            reloadPskKeys(settings);
            if (const auto runningServer = server())
            {
                ClusterStore cursorStore(pool);
                runningServer->cluster()->notifyPskKeysChanged(to_string(cursorStore.pskCursor()).c_str());
            }
        }

        // Separate from the broker's keys, and reached by the same action: the screen holds both,
        // and either can be saved without disturbing the other.
        if (action == "set" && !input.m_web_service_keys.isNull())
        {
            installWebServiceCertificate(input.m_web_service_keys, output);
        }

        // Reported whatever the action was, so that a page which has just installed a certificate
        // shows what is now in place without asking again.
        reportWebServiceKeys(settings, output.m_web_service_keys);
        reportPeerCertificates(output);
        reportPskIdentities(settings, output);

        if (mutating)
        {
            std::string target = "ssl_keys";
            if (action == "trust-peer" || action == "distrust-peer")
            {
                target = std::string(input.m_peer.m_name.asString().c_str());
            }
            else if (action == "psk-set" || action == "psk-remove")
            {
                target = std::string(input.m_psk_identity.m_identity.asString().c_str());
            }
            auditEvent(user.m_username, "ssl_keys." + action, target, authentication);
        }

        output.m_result.m_success = true;
    }
    catch (const sptk::HTTPException&) { throw; }
    catch (const Exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.message();
    }
    catch (const std::exception& e)
    {
        // Backstop: anything thrown here that is not an sptk::Exception would otherwise escape
        // the handler and leave the caller waiting for a response that never comes, rather than
        // showing the reason.
        output.m_result.m_success = false;
        output.m_result.m_description = e.what();
    }
}

void ControlService::installWebServiceCertificate(const CWebServiceKeys& keys, CSSLKeysControlResponse& output) const
{
    const auto certificateContent = keys.m_certfile.asString();
    const auto privateKeyContent = keys.m_keyfile.asString();

    // Both together, or neither. A certificate installed over a key that does not match it leaves
    // the interface unable to complete a single handshake, and the page that would fix it is the
    // one that has just stopped answering. Replacing only the certificate at renewal time means
    // sending the key that goes with it, which the administrator has.
    if (certificateContent.empty() || privateKeyContent.empty())
    {
        throw Exception("Installing a certificate for the configuration interface needs both the "
            "certificate and its private key.");
    }

    // Checked before a single byte is written: a certificate written over a key it does not
    // match, or bytes that are not a PEM pair at all, would leave the interface unable to
    // complete a handshake - and this page is where it would be repaired.
    const auto problems = checkTlsMaterialContent(certificateContent, privateKeyContent);
    if (!problems.empty())
    {
        string description;
        for (const auto& problem: problems)
        {
            description += problem + "\n";
        }
        throw Exception(description);
    }

    const auto [certificateFile, privateKeyFile] = webServiceKeyFiles();
    writeCertificate(certificateFile.parent_path(), certificateFile.filename().string(),
                     certificateContent, certificateFile.string());
    writeCertificate(privateKeyFile.parent_path(), privateKeyFile.filename().string(),
                     privateKeyContent, privateKeyFile.string(), true);

    applyWebServiceCertificate(certificateFile, privateKeyFile, output);
}

void ControlService::reissueWebServiceCertificate(CSSLKeysControlResponse& output) const
{
    const auto [certificateFile, privateKeyFile] = webServiceKeyFiles();

    // Reissued rather than created: create() leaves an existing pair alone, which is what makes it
    // safe to call at every start and useless here - this is asked for exactly when the pair that
    // is there is the problem. The previous files are kept beside the new ones.
    String description;
    SelfSignedCertificate::reissue(certificateFile, privateKeyFile,
                                   getSettings()->nodeHostName(), description);

    applyWebServiceCertificate(certificateFile, privateKeyFile, output);
}

void ControlService::trustPeerCertificate(const CPeerCertificate& peer)
{
    const auto name = String(peer.m_name.asString()).trim();
    if (name.empty())
    {
        throw Exception("A trusted node needs a name to be kept under.");
    }

    // The name becomes a file name. The schema's Name type already excludes separators, and this
    // is the second lock on the same door: a name that walked out of the directory would let one
    // API call write a certificate anywhere the service can reach.
    if (name.find_first_of("/\\.") != String::npos)
    {
        throw Exception("A trusted node's name cannot contain dots or path separators.");
    }

    const Buffer certificate(peer.m_certificate.asString());
    if (certificate.empty())
    {
        throw Exception("No certificate was sent for " + name + ".");
    }

    const auto directory = Settings::peerCertificatesDirectory();
    if (!filesystem::exists(directory) && !filesystem::create_directories(directory))
    {
        throw Exception("Unable to create directory " + directory.string());
    }

    const auto certificateFile = directory / (name + ".crt").c_str();
    certificate.saveToFile(certificateFile);

    // Read back before it counts as trusted: a file that OpenSSL cannot parse would be silently
    // skipped when the bundle is loaded, leaving a link that looks verified and is not.
    if (SelfSignedCertificate::describe(certificateFile).empty())
    {
        filesystem::remove(certificateFile);
        throw Exception("What was sent for " + name + " is not a certificate this can read.");
    }

    (void) Settings::buildPeerCertificateBundle();
}

void ControlService::distrustPeerCertificate(const CPeerCertificate& peer)
{
    const auto name = String(peer.m_name.asString()).trim();
    if (name.empty() || name.find_first_of("/\\.") != String::npos)
    {
        throw Exception("That is not a name a trusted node is kept under.");
    }

    const auto certificateFile = Settings::peerCertificatesDirectory() / (name + ".crt").c_str();
    if (!filesystem::exists(certificateFile))
    {
        throw Exception("No trusted node is kept under the name " + name + ".");
    }

    filesystem::remove(certificateFile);
    (void) Settings::buildPeerCertificateBundle();
}

void ControlService::reportPskIdentities(Settings& settings, CSSLKeysControlResponse& output)
{
    const auto pool = settings.accountsPool();
    if (!pool)
    {
        return;
    }

    ClusterStore store(pool);
    for (const auto& key: store.pskIdentities())
    {
        CPskIdentity entry;
        entry.m_identity = key.m_identity;
        entry.m_enabled = key.m_enabled;
        output.m_psk_identities.push_back(entry);
    }
}

void ControlService::reloadPskKeys(Settings& settings)
{
    const auto runningServer = server();
    if (!runningServer)
    {
        return;
    }

    try
    {
        const auto keys = settings.sslKeysControl("get", CSSLKeys {});
        const auto psk = settings.effectivePskKeys();
        const auto verifyDepth = keys.m_verify_depth.asInteger();
        const auto verifyMode = verifyDepth ? SSL_VERIFY_PEER | SSL_VERIFY_CLIENT_ONCE : SSL_VERIFY_NONE;

        auto sslKeys = make_shared<SSLKeys>(keys.m_keyfile.asString().c_str(),
                                            keys.m_certfile.asString().c_str(),
                                            "", keys.m_cafile.asString().c_str(),
                                            verifyMode, verifyDepth, psk.m_file);
        if (!psk.m_identities.empty())
        {
            sslKeys->setPskIdentities(psk.m_identities);
        }
        runningServer->setSSLKeys(sslKeys);
    }
    catch (const Exception& e)
    {
        runningServer->logMessage(LogSubject::ServerEvents, LogPriority::Error,
                                  string("The pre-shared keys were stored but could not be loaded: ") + e.message());
    }
}

void ControlService::reportPeerCertificates(CSSLKeysControlResponse& output)
{
    output.m_peers.clear();

    error_code errorCode;
    if (const auto directory = Settings::peerCertificatesDirectory();
        filesystem::exists(directory, errorCode))
    {
        for (const auto& entry: filesystem::directory_iterator(directory, errorCode))
        {
            if (!entry.is_regular_file() || entry.path().extension() != ".crt")
            {
                continue;
            }

            CPeerCertificate peer;
            peer.m_name = entry.path().stem().string();
            // Described, not sent: a listing of twenty peers does not need twenty certificates in
            // it, and what identifies one at a glance is its fingerprint.
            peer.m_description = SelfSignedCertificate::describe(entry.path());
            output.m_peers.push_back(peer);
        }
    }

    // This node's own certificate, which is what the other nodes have to be given. Reported so
    // that setting up a link does not need a shell on this machine.
    if (const auto [certificateFile, privateKeyFile] = Settings::nodeKeyFiles();
        filesystem::exists(certificateFile, errorCode))
    {
        Buffer certificate;
        certificate.loadFromFile(certificateFile);
        output.m_node_certificate = String(certificate.c_str(), certificate.size());
    }
}

void ControlService::applyWebServiceCertificate(const filesystem::path&  certificateFile,
                                                const filesystem::path&  privateKeyFile,
                                                CSSLKeysControlResponse& output) const
{
    recordWebServiceKeys(*getSettings(), certificateFile, privateKeyFile);

    if (string reason;
        !m_controller->updateControlServiceKeys(certificateFile, privateKeyFile, reason))
    {
        // Installed and recorded either way: what did not happen is handing the keys to the
        // listener. Reported as a note on a successful call rather than as a failure, because
        // calling it a failure would suggest the files are not there.
        output.m_result.m_description = "The certificate is installed. The interface could not "
                                        "take it: " +
                                        reason;
        return;
    }

    // Nothing more to say: SPTK notices that the key files have been replaced and builds a new TLS
    // context for them, so connections made from here on get the certificate above. Connections
    // already open keep the one they were made with, including the one this reply is travelling
    // on - which is what keeps installing a certificate from cutting off the page that did it.
}

void ControlService::LimitsControl(const CLimitsControl& input, CLimitsControlResponse& output, HttpAuthentication* authentication)
{
    try
    {
        std::set<std::string> permissions;
        CUser user;
        authenticate(authentication, user, permissions);
        requirePermission(user, permissions, "LimitsControl",
                          admin_permissions::edit_config, authentication);
        const auto action = input.m_action.asString();
        const bool mutating = action == "set";
        if (mutating)
        {
            auditPrepare();
        }
        if (action == "set")
        {
            CServerLimits serverLimits(input.m_server_limits);
            CQueueLimits  queueLimits(input.m_queue_limits);
            getSettings()->limitsControl(input.m_action, serverLimits, queueLimits);
            // Two of these belong to a running thread rather than to the next start: how often
            // $SYS is refreshed, and whether accepted sockets get TCP_NODELAY.
            if (const auto runningServer = server())
            {
                if (auto* statistics = runningServer->systemStatistics(); statistics != nullptr)
                {
                    statistics->setScanInterval(std::chrono::seconds(
                        getSettings()->m_server_limits.m_sys_interval.isNull()
                            ? 1
                            : getSettings()->m_server_limits.m_sys_interval.asInteger()));
                }
                runningServer->setTcpNoDelay(getSettings()->m_server_limits.m_set_tcp_nodelay.isNull() ||
                                             getSettings()->m_server_limits.m_set_tcp_nodelay.asBool());
                // The publish path reads the behaviour-policy snapshot, not server_limits
                // directly: without this, a changed duplicate or rate-limit setting would only
                // take effect at the next restart unless a managed policy overrode it.
                runningServer->reloadBehaviourPolicies();
            }
        }
        else if (action == "get")
        {
            getSettings()->limitsControl(input.m_action, output.m_server_limits, output.m_queue_limits);
        }
        if (mutating)
        {
            auditEvent(user.m_username, "limits.set", "server_limits,queue_limits", authentication);
        }
        output.m_result.m_success = true;
    }
    catch (const sptk::HTTPException&) { throw; }
    catch (const Exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.message();
    }
    catch (const std::exception& e)
    {
        // Backstop: anything thrown here that is not an sptk::Exception would otherwise escape
        // the handler and leave the caller waiting for a response that never comes, rather than
        // showing the reason.
        output.m_result.m_success = false;
        output.m_result.m_description = e.what();
    }
}

namespace {

/**
 * @brief Pulls a value out of a Redis INFO section.
 *
 * INFO returns one bulk string of "name:value" lines rather than a structured reply, so the
 * field wanted has to be found in it.
 *
 * @param info      Text as INFO returned it.
 * @param fieldName Field to find, without its colon.
 * @return the value, or 0 when the field is absent.
 */
uint64_t redisInfoValue(const string& info, const string& fieldName)
{
    const auto fieldStart = info.find("\n" + fieldName + ":");
    if (fieldStart == string::npos)
    {
        return 0;
    }
    const auto valueStart = fieldStart + fieldName.length() + 2;
    return strtoull(info.c_str() + valueStart, nullptr, 10);
}

/**
 * @brief Whether a Redis host is this machine.
 *
 * Disk figures are only worth showing for a local Redis: for a remote one they would describe
 * this host's filesystem while labelled as the database's, which is worse than showing nothing.
 *
 * Loopback names and addresses are recognised directly; anything else is compared against the
 * addresses this host actually answers on, so a Redis reached by the machine's own hostname or
 * LAN address is still recognised as local.
 */
bool isLocalHost(const string& hostName)
{
    if (hostName.empty() || hostName == "localhost" || hostName == "127.0.0.1" || hostName == "::1")
    {
        return true;
    }

    try
    {
        if (Host(hostName, 0).toString(false) == Host("localhost", 0).toString(false))
        {
            return true;
        }

        constexpr size_t               maxHostNameLength = 256;
        array<char, maxHostNameLength> thisHostName{};
        if (gethostname(thisHostName.data(), static_cast<int>(thisHostName.size() - 1)) == 0 &&
            hostName == string(thisHostName.data()))
        {
            return true;
        }
    }
    catch (const Exception&)
    {
        // An address that cannot be resolved is not one we can call local.
        return false;
    }

    return false;
}

} // namespace

void ControlService::PrometheusControl(const CPrometheusControl& input, CPrometheusControlResponse& output,
                                       HttpAuthentication* authentication)
{
    try
    {
        std::set<std::string> permissions;
        CUser user;
        authenticate(authentication, user, permissions);
        requirePermission(user, permissions, "PrometheusControl",
                          admin_permissions::manage_extensions, authentication);

        const auto settings = getSettings();
        const auto action = input.m_action.asString();
        const bool mutating = action == "set";
        if (mutating)
        {
            auditPrepare();
        }
        if (action == "set")
        {
            auto values = input.m_settings;
            const auto port = static_cast<int>(values.m_port.isNull() ? 9184 : values.m_port.asInteger());
            if (port <= 1024 || port > 65535)
            {
                throw Exception("The Prometheus port must be a number between 1025 and 65535.");
            }

            const auto bindAddress = String(values.m_bind_ip.asString()).trim();
            values.m_bind_ip = bindAddress.empty() ? String("0.0.0.0") : bindAddress;
            values.m_port = port;

            // A port already serving something else is caught here with a sentence that names the
            // other user, rather than by a bind failure the screen would show as a bare errno.
            for (const auto& listener: settings->m_connections.m_listener)
            {
                if (listener.m_port.asInteger() == port &&
                    (listener.m_enable.isNull() || listener.m_enable.asBool()))
                {
                    throw Exception("Port " + to_string(port) + " is already used by listener " +
                                    listener.m_name.asString() + ".");
                }
            }
            if (settings->m_web_service.m_listener_port.asInteger() == port)
            {
                throw Exception("Port " + to_string(port) + " is already used by the configuration interface.");
            }

            const auto username = String(values.m_username.asString()).trim();
            const auto password = values.m_password.asString();
            values.m_username = username;
            if (username.empty())
            {
                // No username means no authentication; a password on its own would be a secret
                // that authenticates nobody.
                if (!password.empty() && password != "*****")
                {
                    throw Exception("A Prometheus password requires a username.");
                }
                values.m_password = "";
            }
            else
            {
                if (username.find_first_of(": \t\r\n") != String::npos)
                {
                    throw Exception("The Prometheus username cannot contain a colon or whitespace.");
                }
                if (password.empty())
                {
                    throw Exception("A Prometheus username requires a password.");
                }
                if (password != "*****" && password.length() < 8)
                {
                    throw Exception("The Prometheus password must be at least 8 characters.");
                }
            }

            const auto previous = settings->prometheusSettings();
            settings->setPrometheusSettings(values);
            string reason;
            if (!m_controller->applyPrometheusSettings(reason))
            {
                // The setting was written before the endpoint was replaced. Put back what was
                // there and say why, rather than leaving a file that promises a listener which
                // is not there.
                settings->setPrometheusSettings(previous);
                string ignored;
                m_controller->applyPrometheusSettings(ignored);
                throw Exception("The Prometheus endpoint did not start: " + reason);
            }
        }
        else if (action != "get")
        {
            throw Exception("Unknown Prometheus action: " + action);
        }

        output.m_settings = settings->prometheusSettings();
        output.m_listening = m_controller->prometheusListening();
        if (mutating)
        {
            auditEvent(user.m_username, "prometheus.set", "prometheus", authentication);
        }
        output.m_result.m_success = true;
    }
    catch (const sptk::HTTPException&) { throw; }
    catch (const Exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.message();
    }
    catch (const std::exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.what();
    }
}

void ControlService::OtlpControl(const COtlpControl& input, COtlpControlResponse& output,
                                 HttpAuthentication* authentication)
{
    try
    {
        std::set<std::string> permissions;
        CUser user;
        authenticate(authentication, user, permissions);
        requirePermission(user, permissions, "OtlpControl",
                          admin_permissions::manage_extensions, authentication);

        const auto settings = getSettings();
        const auto action = input.m_action.asString();
        const bool mutating = action == "set";
        if (mutating)
        {
            auditPrepare();
        }
        if (action == "set")
        {
            auto values = input.m_settings;

            // Normalise what the interface allows to be sent with padding, then let the shared
            // validator refuse the values the exporter and configuration loader both reject.
            values.m_endpoint = String(values.m_endpoint.asString()).trim();

            const auto interval = static_cast<int>(
                values.m_interval_seconds.isNull() ? 60 : values.m_interval_seconds.asInteger());
            values.m_interval_seconds = interval;

            values.m_username = String(values.m_username.asString()).trim();
            values.m_log_min_priority = String(values.m_log_min_priority.asString()).trim().toLowerCase();

            Settings::validateOtlpSettings(values);

            const auto previous = settings->otlpSettings(false);
            settings->setOtlpSettings(values);
            string reason;
            m_controller->applyOtlpSettings(reason);
            if (values.m_enabled.asBool() && !m_controller->otlpActive())
            {
                // The setting was written before the exporter was replaced. Put back what was
                // there and say why, rather than leaving a file that promises an export which
                // is not running.
                settings->setOtlpSettings(previous);
                string ignored;
                m_controller->applyOtlpSettings(ignored);
                throw Exception("The OTLP exporter did not start: " + reason);
            }
        }
        else if (action != "get")
        {
            throw Exception("Unknown OTLP action: " + action);
        }

        output.m_settings = settings->otlpSettings();
        output.m_active = m_controller->otlpActive();
        if (mutating)
        {
            auditEvent(user.m_username, "otlp.set", "otlp", authentication);
        }
        output.m_result.m_success = true;
    }
    catch (const sptk::HTTPException&) { throw; }
    catch (const Exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.message();
    }
    catch (const std::exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.what();
    }
}

void ControlService::HistoryControl(const CHistoryControl& input, CHistoryControlResponse& output,
                                    HttpAuthentication* authentication)
{
    try
    {
        std::set<std::string> permissions;
        CUser user;
        authenticate(authentication, user, permissions);
        const auto action = input.m_action.asString();
        requirePermission(user, permissions, "HistoryControl",
                          action == "get" ? admin_permissions::read_state
                                          : admin_permissions::manage_extensions,
                          authentication);

        const auto settings = getSettings();
        const bool mutating = action == "set";
        if (mutating)
        {
            auditPrepare();
        }
        if (action == "set")
        {
            const auto values = input.m_settings;
            const auto enabled = !values.m_enabled.isNull() && values.m_enabled.asBool();
            const auto previous = settings->historySettings();
            settings->setHistorySettings(values);
            string reason;
            m_controller->applyHistorySettings(reason);
            if (enabled && !m_controller->historyActive())
            {
                // The setting was written before the sampler was replaced. Put back what was
                // there and say why, rather than leaving a setting that promises a history which
                // is not recorded.
                settings->setHistorySettings(previous);
                string ignored;
                m_controller->applyHistorySettings(ignored);
                throw Exception("The metric history did not start: " + reason);
            }
        }
        else if (action != "get")
        {
            throw Exception("Unknown history action: " + action);
        }

        output.m_settings = settings->historySettings();
        output.m_active = m_controller->historyActive();
        if (mutating)
        {
            auditEvent(user.m_username, "history.set", "history", authentication);
        }
        output.m_result.m_success = true;
    }
    catch (const sptk::HTTPException&) { throw; }
    catch (const Exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.message();
    }
    catch (const std::exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.what();
    }
}

void ControlService::GetMetricsHistory(const CGetMetricsHistory& input, CGetMetricsHistoryResponse& output,
                                       HttpAuthentication* authentication)
{
    try
    {
        std::set<std::string> permissions;
        CUser user;
        authenticate(authentication, user, permissions);
        requirePermission(user, permissions, "GetMetricsHistory",
                          admin_permissions::read_state, authentication);

        const auto settings = getSettings();
        const auto hours = input.m_hours.isNull() ? 24 : static_cast<int>(input.m_hours.asInteger());
        if (hours < 1)
        {
            throw Exception("The configuration key 'hours' should not be less than one.");
        }

        std::vector<MetricsSample> samples;
        if (const auto pool = settings->accountsPool())
        {
            MetricsHistory::read(pool, settings->nodeIdentity().c_str(), hours, samples);
        }

        for (const auto& sample: samples)
        {
            CMetricsSample record;
            record.m_timestamp = static_cast<int64_t>(sample.timestamp);
            record.m_cpu_percent_total = sample.host.m_cpuPercentTotal;
            record.m_cpu_percent_process = sample.host.m_cpuPercentProcess;
            record.m_memory_used = static_cast<int64_t>(sample.host.m_memoryUsed);
            record.m_memory_available = static_cast<int64_t>(sample.host.m_memoryAvailable);
            record.m_memory_used_by_process = static_cast<int64_t>(sample.host.m_memoryUsedByProcess);
            if (sample.broker)
            {
                const auto& broker = *sample.broker;
                record.m_clients_connected = static_cast<int64_t>(broker.clientsConnected);
                record.m_messages_sent = static_cast<int64_t>(broker.messagesSent);
                record.m_publish_received = static_cast<int64_t>(broker.publishReceived);
                record.m_publish_sent = static_cast<int64_t>(broker.publishSent);
                record.m_publish_dropped = static_cast<int64_t>(broker.publishDropped);
                record.m_queue_send = static_cast<int64_t>(broker.queueSend);
                record.m_queue_delivery = static_cast<int64_t>(broker.queueDelivery);
                record.m_messages_received = static_cast<int64_t>(broker.messagesReceived);
                record.m_bytes_received = static_cast<int64_t>(broker.bytesReceived);
                record.m_bytes_sent = static_cast<int64_t>(broker.bytesSent);
            }
            output.m_samples.push_back(record);
        }
        output.m_result.m_success = true;
    }
    catch (const sptk::HTTPException&) { throw; }
    catch (const Exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.message();
    }
    catch (const std::exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.what();
    }
}

void ControlService::AlertControl(const CAlertControl& input, CAlertControlResponse& output,
                                  HttpAuthentication* authentication)
{
    try
    {
        std::set<std::string> permissions;
        CUser user;
        authenticate(authentication, user, permissions);
        requirePermission(user, permissions, "AlertControl",
                          admin_permissions::manage_extensions, authentication);

        const auto settings = getSettings();
        const auto action = input.m_action.asString();
        const bool mutating = action == "set";
        if (mutating)
        {
            auditPrepare();
        }
        if (action == "set")
        {
            auto values = input.m_settings;

            // Normalise what the interface allows to be sent with padding, then let the shared
            // validator refuse the values the engine and configuration loader both reject.
            for (auto& rule: values.m_rules)
            {
                rule.m_name = String(rule.m_name.asString()).trim();
            }

            const auto previous = settings->alertsSettings();
            settings->setAlertsSettings(values);
            m_controller->applyAlertsSettings();
            // Enabled with no rules has nothing to evaluate, which is a valid resting state; a
            // rule that was written but did not start is what must not be left behind.
            const auto enabledWithRules = !values.m_enabled.isNull() && values.m_enabled.asBool() &&
                                          !values.m_rules.empty();
            if (enabledWithRules && !m_controller->alertsActive())
            {
                // The setting was written before the engine was replaced. Put back what was
                // there and say why, rather than leaving rules that promise an evaluation which
                // is not running.
                settings->setAlertsSettings(previous);
                m_controller->applyAlertsSettings();
                throw Exception("The alert rules did not start.");
            }
        }
        else if (action != "get")
        {
            throw Exception("Unknown alert action: " + action);
        }

        output.m_settings = settings->alertsSettings();
        output.m_active = m_controller->alertsActive();
        if (mutating)
        {
            auditEvent(user.m_username, "alerts.set", "alerts", authentication);
        }
        output.m_result.m_success = true;
    }
    catch (const sptk::HTTPException&) { throw; }
    catch (const Exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.message();
    }
    catch (const std::exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.what();
    }
}

void ControlService::GetAlerts(const CGetAlerts& input, CGetAlertsResponse& output,
                               HttpAuthentication* authentication)
{
    try
    {
        std::set<std::string> permissions;
        CUser user;
        authenticate(authentication, user, permissions);
        requirePermission(user, permissions, "GetAlerts",
                          admin_permissions::read_state, authentication);

        for (const auto& state: m_controller->alertStates())
        {
            CAlertState record;
            record.m_rule = String(state.rule.c_str());
            record.m_firing = state.firing;
            if (state.since.has_value())
            {
                record.m_since = static_cast<int64_t>(*state.since);
            }
            record.m_value = state.value;
            record.m_metric = String(state.metric.c_str());
            record.m_condition = String(state.condition.c_str());
            record.m_threshold = state.threshold;
            output.m_alerts.push_back(record);
        }
        output.m_result.m_success = true;
    }
    catch (const sptk::HTTPException&) { throw; }
    catch (const Exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.message();
    }
    catch (const std::exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.what();
    }
}

void ControlService::TraceControl(const CTraceControl& input, CTraceControlResponse& output,
                                  HttpAuthentication* authentication)
{
    try
    {
        std::set<std::string> permissions;
        CUser user;
        authenticate(authentication, user, permissions);
        requirePermission(user, permissions, "TraceControl",
                          admin_permissions::manage_extensions, authentication);

        const auto manager = m_controller->traceManager();
        if (!manager)
        {
            throw Exception("Trace recordings are not available on this node.");
        }

        const std::string action(input.m_action.asString().c_str());
        const bool audited = action == "create" || action == "stop" || action == "delete" || action == "download";
        if (audited)
        {
            auditPrepare();
        }

        const auto fill = [](const TraceRecordingView& view, CTraceRecording& record)
        {
            record.m_id = String(view.id.c_str());
            record.m_active = view.active;
            record.m_end_reason = String(view.endReason.c_str());
            record.m_client_id = String(view.clientId.c_str());
            record.m_topic_filter = String(view.topicFilter.c_str());
            record.m_packet_types = String(view.packetTypes.c_str());
            record.m_started_at = static_cast<int>(view.startedAt);
            record.m_ended_at = static_cast<int>(view.endedAt);
            record.m_max_seconds = view.maxSeconds;
            record.m_max_bytes = view.maxBytes;
            record.m_bytes_written = static_cast<int>(view.bytesWritten);
            record.m_packets_written = static_cast<int>(view.packetsWritten);
            record.m_dropped_packets = static_cast<int>(view.droppedPackets);
            record.m_file_name = String(view.fileName.c_str());
        };

        string target;
        try
        {
            if (action == "list")
            {
                for (const auto& view: manager->list())
                {
                    CTraceRecording record;
                    fill(view, record);
                    output.m_recordings.push_back(std::move(record));
                }
                output.m_result.m_success = true;
                return;
            }

            if (action == "create")
            {
                TraceFilter filter;
                filter.maxSeconds = TraceManager::DefaultSeconds;
                filter.maxBytes = TraceManager::DefaultBytes;
                if (!input.m_settings.isNull())
                {
                    const auto& settings = input.m_settings;
                    if (!settings.m_client_id.isNull())
                        filter.clientId = settings.m_client_id.asString().c_str();
                    if (!settings.m_topic_filter.isNull())
                        filter.topicFilter = settings.m_topic_filter.asString().c_str();
                    if (!settings.m_packet_types.isNull())
                        filter.packetTypes = settings.m_packet_types.asString().c_str();
                    if (!settings.m_max_seconds.isNull())
                        filter.maxSeconds = static_cast<int>(settings.m_max_seconds.asInteger());
                    if (!settings.m_max_bytes.isNull())
                        filter.maxBytes = static_cast<int>(settings.m_max_bytes.asInteger());
                }
                const auto view = manager->start(filter);
                target = view.id;
                fill(view, output.m_recording);
                output.m_result.m_success = true;
                auditEvent(user.m_username, "trace.create", target, authentication);
                return;
            }

            const auto id = std::string(input.m_id.asString().c_str());
            if (id.empty())
            {
                throw Exception("A trace recording id is required for action '" + action + "'.");
            }
            target = id;
            if (action == "stop")
            {
                const auto view = manager->stop(id);
                fill(view, output.m_recording);
            }
            else if (action == "delete")
            {
                manager->remove(id);
            }
            else if (action == "download")
            {
                string       fileName;
                const string content = manager->download(id, fileName);
                output.m_file_name = String(fileName.c_str());
                output.m_content = String(content.c_str(), content.size());
            }
            else
            {
                throw Exception("Unknown trace action: " + action);
            }
            output.m_result.m_success = true;
            auditEvent(user.m_username, "trace." + action, target, authentication);
            return;
        }
        catch (const Exception& e)
        {
            if (audited)
            {
                auditEvent(user.m_username, "trace." + action, target, authentication, false, e.message().c_str());
            }
            throw;
        }
        catch (const std::exception& e)
        {
            if (audited)
            {
                auditEvent(user.m_username, "trace." + action, target, authentication, false, e.what());
            }
            throw;
        }
    }
    catch (const sptk::HTTPException&) { throw; }
    catch (const Exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.message();
    }
    catch (const std::exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.what();
    }
}

void ControlService::GetDiagnosticArchive(const CGetDiagnosticArchive&, CGetDiagnosticArchiveResponse& output,
                                          HttpAuthentication* authentication)
{
    try
    {
        std::set<std::string> permissions;
        CUser user;
        authenticate(authentication, user, permissions);
        requirePermission(user, permissions, "GetDiagnosticArchive",
                          admin_permissions::backup, authentication);
        auditPrepare(true);

        std::string fileName;
        std::string bytes;
        try
        {
            bytes = m_controller->createDiagnosticArchive(fileName);
        }
        catch (const Exception& e)
        {
            auditEvent(user.m_username, "diagnostic.download", fileName, authentication, false,
                       e.message().c_str());
            throw;
        }
        catch (const std::exception& e)
        {
            auditEvent(user.m_username, "diagnostic.download", fileName, authentication, false, e.what());
            throw;
        }

        Buffer source(bytes.c_str(), bytes.size());
        String encoded;
        Base64::encode(encoded, source);
        output.m_file_name = String(fileName.c_str());
        output.m_content = encoded;
        output.m_size_bytes = static_cast<int>(bytes.size());
        output.m_result.m_success = true;
        auditEvent(user.m_username, "diagnostic.download", fileName, authentication);
    }
    catch (const sptk::HTTPException&) { throw; }
    catch (const Exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.message();
    }
    catch (const std::exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.what();
    }
}

void ControlService::GetBackupArchive(const CGetBackupArchive& input, CGetBackupArchiveResponse& output,
                                      HttpAuthentication* authentication)
{
    try
    {
        std::set<std::string> permissions;
        CUser user;
        authenticate(authentication, user, permissions);
        requirePermission(user, permissions, "GetBackupArchive",
                          admin_permissions::backup, authentication);
        auditPrepare(true);

        const auto fieldText = [](const sptk::WSString& field)
        {
            return field.isNull() ? std::string {} : std::string(field.asString().c_str());
        };
        const auto trim = [](const std::string& text)
        {
            const auto first = text.find_first_not_of(" \t\r\n");
            if (first == std::string::npos)
            {
                return std::string {};
            }
            const auto last = text.find_last_not_of(" \t\r\n");
            return text.substr(first, last - first + 1);
        };
        const auto directory = trim(fieldText(input.m_directory));
        const auto requestedName = trim(fieldText(input.m_name));

        std::string fileName;
        std::string bytes;
        std::string filePath;
        try
        {
            bytes = m_controller->createBackupArchive(fileName);
            if (!directory.empty())
            {
                const auto saved = saveArchiveFile(bytes, directory,
                                                   requestedName.empty() ? fileName : requestedName, true);
                fileName = saved.fileName;
                filePath = saved.filePath;
            }
        }
        catch (const Exception& e)
        {
            const auto target = filePath.empty() ? fileName : filePath;
            auditEvent(user.m_username, "backup.create", target, authentication, false,
                       e.message().c_str());
            throw;
        }
        catch (const std::exception& e)
        {
            const auto target = filePath.empty() ? fileName : filePath;
            auditEvent(user.m_username, "backup.create", target, authentication, false, e.what());
            throw;
        }

        output.m_file_name = String(fileName.c_str());
        output.m_size_bytes = static_cast<int>(bytes.size());
        if (filePath.empty())
        {
            Buffer source(bytes.c_str(), bytes.size());
            String encoded;
            Base64::encode(encoded, source);
            output.m_content = encoded;
        }
        else
        {
            output.m_content = String("");
            output.m_file_path = String(filePath.c_str());
        }
        output.m_result.m_success = true;
        auditEvent(user.m_username, "backup.create", filePath.empty() ? fileName : filePath,
                   authentication);
    }
    catch (const sptk::HTTPException&) { throw; }
    catch (const Exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.message();
    }
    catch (const std::exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.what();
    }
}

void ControlService::GetTemplateArchive(const CGetTemplateArchive& input, CGetTemplateArchiveResponse& output,
                                        HttpAuthentication* authentication)
{
    try
    {
        std::set<std::string> permissions;
        CUser user;
        authenticate(authentication, user, permissions);
        requirePermission(user, permissions, "GetTemplateArchive",
                          admin_permissions::backup, authentication);
        auditPrepare(true);

        const auto fieldText = [](const sptk::WSString& field)
        {
            return field.isNull() ? std::string {} : std::string(field.asString().c_str());
        };
        const auto trim = [](const std::string& text)
        {
            const auto first = text.find_first_not_of(" \t\r\n");
            if (first == std::string::npos)
            {
                return std::string {};
            }
            const auto last = text.find_last_not_of(" \t\r\n");
            return text.substr(first, last - first + 1);
        };
        const auto directory = trim(fieldText(input.m_directory));
        const auto requestedName = trim(fieldText(input.m_name));

        std::string fileName;
        std::string bytes;
        std::string filePath;
        try
        {
            bytes = m_controller->createTemplateArchive(fileName);
            if (!directory.empty())
            {
                const auto saved = saveArchiveFile(bytes, directory,
                                                   requestedName.empty() ? fileName : requestedName, false);
                fileName = saved.fileName;
                filePath = saved.filePath;
            }
        }
        catch (const Exception& e)
        {
            const auto target = filePath.empty() ? fileName : filePath;
            auditEvent(user.m_username, "template.create", target, authentication, false,
                       e.message().c_str());
            throw;
        }
        catch (const std::exception& e)
        {
            const auto target = filePath.empty() ? fileName : filePath;
            auditEvent(user.m_username, "template.create", target, authentication, false, e.what());
            throw;
        }

        output.m_file_name = String(fileName.c_str());
        output.m_size_bytes = static_cast<int>(bytes.size());
        if (filePath.empty())
        {
            Buffer source(bytes.c_str(), bytes.size());
            String encoded;
            Base64::encode(encoded, source);
            output.m_content = encoded;
        }
        else
        {
            output.m_content = String("");
            output.m_file_path = String(filePath.c_str());
        }
        output.m_result.m_success = true;
        auditEvent(user.m_username, "template.create", filePath.empty() ? fileName : filePath,
                   authentication);
    }
    catch (const sptk::HTTPException&) { throw; }
    catch (const Exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.message();
    }
    catch (const std::exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.what();
    }
}

void ControlService::GetBackupDefaults(const CGetBackupDefaults& input, CGetBackupDefaultsResponse& output,
                                       HttpAuthentication* authentication)
{
    try
    {
        std::set<std::string> permissions;
        CUser user;
        authenticate(authentication, user, permissions);
        requirePermission(user, permissions, "GetBackupDefaults",
                          admin_permissions::backup, authentication);
        const auto settings = m_controller->getSettings();
        if (!settings)
        {
            throw Exception("The node settings are not available.");
        }
        const auto defaultDirectory = defaultBackupDirectory(*settings);
        output.m_directory = String(defaultDirectory.c_str());
        output.m_backup_name = String(defaultBackupFileName(*settings).c_str());
        output.m_template_name = String(defaultTemplateFileName(*settings).c_str());

        const auto trim = [](const std::string& text)
        {
            const auto first = text.find_first_not_of(" \t\r\n");
            if (first == std::string::npos)
            {
                return std::string {};
            }
            const auto last = text.find_last_not_of(" \t\r\n");
            return text.substr(first, last - first + 1);
        };
        auto listDirectory = defaultDirectory;
        if (!input.m_directory.isNull())
        {
            const auto requested = trim(std::string(input.m_directory.asString().c_str()));
            if (!requested.empty())
            {
                listDirectory = requested;
            }
        }
        error_code         listError;
        const auto         path = filesystem::absolute(listDirectory).lexically_normal();
        vector<std::string> files;
        if (filesystem::is_directory(path, listError))
        {
            for (const auto& entry: filesystem::directory_iterator(path, listError))
            {
                if (!listError && entry.is_regular_file(listError) && entry.path().extension() == ".zip")
                {
                    files.push_back(entry.path().filename().string());
                }
            }
        }
        sort(files.rbegin(), files.rend());
        for (const auto& name: files)
        {
            WSString value;
            value = String(name.c_str());
            output.m_backup_files.push_back(value);
        }
        output.m_result.m_success = true;
    }
    catch (const sptk::HTTPException&) { throw; }
    catch (const Exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.message();
    }
    catch (const std::exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.what();
    }
}

void ControlService::RestoreBackup(const CRestoreBackup& input, CRestoreBackupResponse& output,
                                   HttpAuthentication* authentication)
{
    try
    {
        std::set<std::string> permissions;
        CUser user;
        authenticate(authentication, user, permissions);
        requirePermission(user, permissions, "RestoreBackup",
                          admin_permissions::backup, authentication);
        auditPrepare(true);

        const auto settings = getSettings();
        const std::string nodeName = settings
                                         ? std::string(settings->m_cluster.m_this_node.m_node_name.asString().c_str())
                                         : std::string("this node");
        const auto trim = [](const std::string& text)
        {
            const auto first = text.find_first_not_of(" \t\r\n");
            if (first == std::string::npos)
            {
                return std::string {};
            }
            const auto last = text.find_last_not_of(" \t\r\n");
            return text.substr(first, last - first + 1);
        };
        std::string dataMode = input.m_data_mode.isNull()
                                   ? std::string("preserve")
                                   : trim(std::string(input.m_data_mode.asString().c_str()));
        for (auto& character: dataMode)
        {
            character = static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
        }
        if (dataMode.empty())
        {
            dataMode = "preserve";
        }
        if (dataMode != "preserve" && dataMode != "restore" && dataMode != "clear")
        {
            throw Exception("Unknown data mode '" + dataMode + "'; use preserve, restore or clear.");
        }
        std::string archiveBytes;
        std::string archiveSource;
        if (!input.m_content.isNull() && !input.m_content.asString().empty())
        {
            Buffer decoded;
            Base64::decode(decoded, input.m_content.asString());
            if (decoded.empty())
            {
                throw Exception("The backup archive content is empty or not valid Base64.");
            }
            archiveBytes.assign(decoded.c_str(), decoded.bytes());
        }
        else
        {
            std::string directoryText = defaultBackupDirectory(*settings);
            if (!input.m_directory.isNull())
            {
                const auto requested = trim(std::string(input.m_directory.asString().c_str()));
                if (!requested.empty())
                {
                    directoryText = requested;
                }
            }
            const auto name = input.m_name.isNull()
                                  ? std::string {}
                                  : trim(std::string(input.m_name.asString().c_str()));
            if (name.empty() || name == "." || name == ".." ||
                name.find('/') != std::string::npos || name.find('\\') != std::string::npos)
            {
                throw Exception("Backup archive name must be a single file name without a directory: '" + name + "'");
            }
            const auto archivePath = filesystem::absolute(directoryText).lexically_normal() / name;
            error_code error;
            if (!filesystem::exists(archivePath, error))
            {
                throw Exception("Backup archive file " + archivePath.string() + ": file not found");
            }
            if (!filesystem::is_regular_file(archivePath, error))
            {
                throw Exception("Backup archive file " + archivePath.string() + ": not a regular file");
            }
            std::ifstream input(archivePath, ios::binary);
            if (!input)
            {
                throw Exception("Backup archive file " + archivePath.string() + ": file is not readable");
            }
            input.seekg(0, ios::end);
            const auto size = input.tellg();
            input.seekg(0, ios::beg);
            if (size > 0)
            {
                archiveBytes.resize(static_cast<size_t>(size));
                input.read(archiveBytes.data(), size);
                archiveBytes.resize(static_cast<size_t>(input.gcount()));
            }
            if (archiveBytes.empty())
            {
                throw Exception("Backup archive file " + archivePath.string() + ": file is empty");
            }
            archiveSource = archivePath.string();
        }

        std::string message;
        try
        {
            m_controller->restoreBackup(string_view(archiveBytes), dataMode, message);
        }
        catch (const Exception& e)
        {
            auditEvent(user.m_username, "backup.restore", nodeName, authentication, false,
                       e.message().c_str());
            throw;
        }
        catch (const std::exception& e)
        {
            auditEvent(user.m_username, "backup.restore", nodeName, authentication, false, e.what());
            throw;
        }

        output.m_message = String(message.c_str());
        output.m_result.m_success = true;
        auditEvent(user.m_username, "backup.restore", nodeName, authentication, true,
                   "data mode: " + dataMode + (archiveSource.empty() ? "" : " from " + archiveSource));
    }
    catch (const sptk::HTTPException&) { throw; }
    catch (const Exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.message();
    }
    catch (const std::exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.what();
    }
}

void ControlService::GetStatistics(const CGetStatistics&, CGetStatisticsResponse& output, HttpAuthentication* authentication)
{
    try
    {
        std::set<std::string> permissions;
        CUser user;
        authenticate(authentication, user, permissions);
        requirePermission(user, permissions, "GetStatistics",
                          admin_permissions::read_state, authentication);

        const auto runningServer = server();
        output.m_server_running = runningServer != nullptr;

        // The broker section is left out entirely while the server is stopped. Sending zeroes
        // would describe an idle broker, which is a different thing from no broker at all.
        if (runningServer)
        {
            if (const auto statistics = runningServer->systemStatistics())
            {
                using enum SystemStatistics::SysTopicKind;
                CBrokerStatistics broker;
                broker.m_clients_connected = static_cast<int64_t>(statistics->getValue(BrokerClientsConnected));
                broker.m_clients_disconnected = static_cast<int64_t>(statistics->getValue(BrokerClientsDisconnected));
                broker.m_clients_maximum = static_cast<int64_t>(statistics->getValue(BrokerClientsMaximum));
                broker.m_clients_total = static_cast<int64_t>(statistics->getValue(BrokerClientsTotal));
                broker.m_messages_received = static_cast<int64_t>(statistics->getValue(BrokerMessagesReceived));
                broker.m_messages_sent = static_cast<int64_t>(statistics->getValue(BrokerMessagesSent));
                broker.m_messages_publish_received = static_cast<int64_t>(statistics->getValue(BrokerMessagesPublishReceived));
                broker.m_messages_publish_sent = static_cast<int64_t>(statistics->getValue(BrokerMessagesPublishSent));
                broker.m_messages_publish_dropped = static_cast<int64_t>(statistics->getValue(BrokerMessagesPublishDropped));
                broker.m_messages_retained = static_cast<int64_t>(statistics->getValue(BrokerMessagesRetainedCount));
                broker.m_messages_stored = static_cast<int64_t>(statistics->getValue(BrokerMessagesStored));
                broker.m_queue_receive = static_cast<int64_t>(statistics->getValue(BrokerQueuesReceive));
                broker.m_queue_send = static_cast<int64_t>(statistics->getValue(BrokerQueuesSend));
                broker.m_queue_delivery = static_cast<int64_t>(statistics->getValue(BrokerQueuesDelivery));
                broker.m_bytes_received = static_cast<int64_t>(statistics->getValue(BrokerLoadBytesReceived));
                broker.m_bytes_sent = static_cast<int64_t>(statistics->getValue(BrokerLoadBytesSent));
                broker.m_subscriptions = static_cast<int64_t>(statistics->getValue(BrokerSubscriptionsCount));
                broker.m_uptime_seconds = static_cast<int64_t>(statistics->brokerUptimeSeconds());
                output.m_broker = broker;
            }
        }

        if (const auto snapshot = m_hostMetrics.read();
            snapshot.m_available)
        {
            CHostStatistics host;
            host.m_cpu_percent_total = snapshot.m_cpuPercentTotal;
            host.m_cpu_percent_process = snapshot.m_cpuPercentProcess;
            host.m_cpu_cores = static_cast<int64_t>(snapshot.m_cpuCores);
            host.m_memory_used_by_process = static_cast<int64_t>(snapshot.m_memoryUsedByProcess);
            host.m_memory_used = static_cast<int64_t>(snapshot.m_memoryUsed);
            host.m_memory_available = static_cast<int64_t>(snapshot.m_memoryAvailable);
            host.m_memory_total = static_cast<int64_t>(snapshot.m_memoryTotal);
            host.m_process_uptime_seconds = static_cast<int64_t>(snapshot.m_processUptimeSeconds);
            output.m_host = host;
        }

        // Only when persistence is configured, and only from INFO: it answers for a remote Redis
        // as readily as a local one, and needs no access to its data directory.
        if (getSettings()->m_persistence.m_enabled.asBool())
        {
            CRedisStatistics redis;
            redis.m_connected = false;

            if (const auto redisStorage = runningServer ? runningServer->getRedisStorage() : nullptr)
            {
                redis.m_host = redisStorage->host().toString();
                const auto statistics = redisStorage->statistics();
                redis.m_connected = statistics.connected;
                if (statistics.connected)
                {
                    if (statistics.keys)
                    {
                        redis.m_keys = *statistics.keys;
                    }
                    if (statistics.usedMemory)
                    {
                        redis.m_used_memory = *statistics.usedMemory;
                    }
                    if (statistics.usedMemoryPeak)
                    {
                        redis.m_used_memory_peak = *statistics.usedMemoryPeak;
                    }

                    // Disk only when both halves are known: that Redis is on this host, and where
                    // it puts its database. Either one missing and the figures would describe the
                    // wrong filesystem.
                    const auto local = isLocalHost(redisStorage->host().hostname());
                    redis.m_is_local = local;
                    if (local && statistics.dataDirectory && !statistics.dataDirectory->empty())
                    {
                        uint64_t diskAvailable = 0;
                        if (uint64_t diskTotal = 0;
                            HostMetrics::readDiskSpace(*statistics.dataDirectory, diskAvailable, diskTotal))
                        {
                            redis.m_data_directory = *statistics.dataDirectory;
                            redis.m_disk_available = static_cast<int64_t>(diskAvailable);
                            redis.m_disk_total = static_cast<int64_t>(diskTotal);
                        }
                    }
                }
            }

            output.m_redis = redis;
        }

        output.m_result.m_success = true;
    }
    catch (const sptk::HTTPException&) { throw; }
    catch (const Exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.message();
    }
    catch (const std::exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.what();
    }
}

/**
 * @brief Count the live state matching the query, and nothing else.
 *
 * The answer is one number: there is no row-returning form, so nothing here can be turned into a
 * listing of clients or topics, and a refused query is refused before the broker is asked
 * anything. The query is parsed first so a malformed one gets the same message whether or not a
 * broker is running.
 */
void ControlService::CountState(const CCountState& input, CCountStateResponse& output, HttpAuthentication* authentication)
{
    try
    {
        std::set<std::string> permissions;
        CUser user;
        authenticate(authentication, user, permissions);
        requirePermission(user, permissions, "CountState",
                          admin_permissions::read_state, authentication);

        const auto query = StateQuery::parse(input.m_query.asString());

        // A stopped broker has no state, which is not the same as no matches: zero would say the
        // question was answered. The same reasoning as GetStatistics leaving its broker section
        // out, said in the words a shell script can print.
        const auto runningServer = server();
        if (!runningServer)
        {
            throw Exception(string("The broker is not running, so it holds no ") + query.targetName() +
                            " to count. Start it and ask again.");
        }

        size_t count = 0;
        switch (query.target())
        {
        case StateTarget::Clients:
            count = runningServer->getClientSessionManager()->countSessions(
                [&query](const SClientSession& session)
                {
                    // A session outlives its connection, so the listener is the current
                    // connection's - absent for a restored session, and then no listener criterion
                    // matches it.
                    const auto connection = session->getConnection();
                    const auto queue = session->getInflightQueue();
                    return query.matchesClient(session->getClientId(),
                                               connection ? connection->listenerKey() : std::string(),
                                               session->isConnected(), session->isCleanSession(),
                                               queue ? queue->size() : 0);
                });
            break;

        case StateTarget::Subscriptions:
            count = runningServer->getSubscriptionManager()->countSubscriptions(
                [&query](const std::string_view filter, const std::string_view clientId)
                {
                    return query.matchesSubscription(filter, clientId);
                });
            break;

        case StateTarget::Topics:
            count = runningServer->getTopicManager()->countTopics(
                [&query](const Topic& topic)
                {
                    // The topic factory caches every name it is asked for, subscription filters
                    // included, and the broker's own namespaces are not the tree an operator is
                    // counting. What remains is a concrete client topic.
                    if (topic.isWildcard() || topic.isShared() || topic.isSystem() || topic.isCluster())
                    {
                        return false;
                    }
                    return query.matchesTopic(topic.name());
                });
            break;
        }

        // xsd:int is what the statistics figures use; a count this large is not a broker this
        // interface can describe anyway, and clamping keeps the reply well-formed rather than
        // wrapping it to a negative number.
        output.m_count = static_cast<int>(std::min(count, static_cast<size_t>(INT_MAX)));
        output.m_result.m_success = true;
    }
    catch (const sptk::HTTPException&) { throw; }
    catch (const Exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.message();
    }
    catch (const std::exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.what();
    }
}

void ControlService::ServerControl(const CServerControl& input, CServerControlResponse& output, HttpAuthentication* authentication)
{
    try
    {
        std::set<std::string> permissions;
        CUser user;
        authenticate(authentication, user, permissions);
        const auto action = input.m_action.asString();
        requirePermission(user, permissions, "ServerControl",
                          action == "status" ? admin_permissions::read_state
                                             : admin_permissions::manage_server,
                          authentication);

        const bool mutating = action == "start" || action == "stop" || action == "reload-extensions" ||
                              action == "pause" || action == "resume" || action == "reload-configuration";
        if (mutating)
        {
            auditPrepare(true);
        }
        bool        auditSuccess = true;
        std::string auditDetail;

        if (action == "start")
        {
            // The dashboard asks before a start whether to discard this node's stored state, and
            // sends the answer here. Absent, persistence.clean_start decides, which is what every
            // other start does - the setting is not changed by this call either way.
            std::optional<bool> cleanStart;
            if (!input.m_clean_state.isNull())
            {
                cleanStart = input.m_clean_state.asBool();
            }

            // A server that will not start is reported, not thrown: the caller is the interface,
            // and the whole point of hosting it outside the server is that it survives to show
            // the reason and let the configuration be corrected.
            if (string reason;
                !m_controller->startServing(reason, cleanStart))
            {
                output.m_message = reason;
                auditSuccess = false;
                auditDetail = reason;
            }
        }
        else if (action == "stop")
        {
            // Stopping keeps the stored state unless the caller says otherwise - the dashboard's
            // stop window asks, and an answer applies to this stop alone.
            std::optional<bool> cleanState;
            if (!input.m_clean_state.isNull())
            {
                cleanState = input.m_clean_state.asBool();
            }
            m_controller->stopServing(cleanState);
        }
        else if (action == "pause")
        {
            m_controller->pauseMqtt();
            output.m_message = String("MQTT paused.");
        }
        else if (action == "resume")
        {
            m_controller->resumeMqtt();
            output.m_message = String("MQTT resumed.");
        }
        else if (action == "reload-configuration")
        {
            string reason;
            if (!m_controller->reloadConfiguration(reason))
            {
                output.m_message = String(reason.c_str());
                auditSuccess = false;
                auditDetail = reason;
            }
            else
            {
                output.m_message = String("Configuration reloaded.");
            }
        }
        else if (action == "reload-extensions")
        {
            const auto report = m_controller->reloadExtensions();
            if (report.failed())
            {
                output.m_result.m_success = false;
                output.m_result.m_description = report.m_problems.join("\n");
                auditEvent(user.m_username, "server." + std::string(action.c_str()), "this node", authentication,
                           false, std::string(report.m_problems.join("\n").c_str()));
                return;
            }

            // Said back even when it is empty, because "nothing had changed" is the answer an
            // operator who edited the wrong file needs, and silence reads as success.
            output.m_message = report.m_notes.empty() ? String("No extension settings had changed.")
                                                      : report.m_notes.join("\n");
        }
        else if (action != "status")
        {
            throw Exception("Unknown action: " + action);
        }

        if (mutating)
        {
            const std::string nodeName(getSettings()->m_cluster.m_this_node.m_node_name.asString().c_str());
            auditEvent(user.m_username, "server." + std::string(action.c_str()),
                       nodeName.empty() ? std::string("this node") : nodeName,
                       authentication, auditSuccess, auditDetail);
        }

        output.m_running = m_controller->isServing();
        output.m_version = Server::getVersion();
        output.m_result.m_success = true;
    }
    catch (const sptk::HTTPException&) { throw; }
    catch (const Exception& e)
    {
        output.m_running = m_controller->isServing();
        output.m_result.m_success = false;
        output.m_result.m_description = e.message();
    }
    catch (const std::exception& e)
    {
        output.m_running = m_controller->isServing();
        output.m_result.m_success = false;
        output.m_result.m_description = e.what();
    }
}

void ControlService::ServiceControl(const CServiceControl& input, CServiceControlResponse& output, HttpAuthentication* authentication)
{
    try
    {
        std::set<std::string> permissions;
        CUser user;
        authenticate(authentication, user, permissions);
        requirePermission(user, permissions, "ServiceControl",
                          admin_permissions::edit_config, authentication);

        const auto action = input.m_action.asString();
        const bool mutating = action == "set";
        if (mutating)
        {
            auditPrepare();
        }
        const auto previousServicePort = getSettings()->m_web_service.m_listener_port.asInteger();
        const auto wasEncrypted = getSettings()->m_web_service.m_encrypted.asBool();
        const auto previousWhitelist = getSettings()->m_web_service.m_whitelist.asString();
        output.m_web_service = getSettings()->serviceControl(input.m_action, input.m_web_service);

        // Moved rather than left for a restart to pick up, exactly as the initial setup does it:
        // the same setting behaving differently depending on which page changed it is a trap.
        // Only the accepting socket changes, so this request is still answered on the connection
        // it arrived on, and a port that cannot be taken leaves the interface where it was.
        output.m_service_restart_required = false;
        if (const auto servicePort = output.m_web_service.m_listener_port.asInteger();
            servicePort != previousServicePort)
        {
            if (string reason;
                !m_controller->moveControlService(static_cast<uint16_t>(servicePort), reason))
            {
                output.m_service_restart_required = true;
                output.m_message = "The configuration interface could not move to port " +
                                   to_string(servicePort) + ": " + reason;
            }
        }

        // The scheme, for the same reason and in the same way. Whether a connection is encrypted
        // is decided by the socket it arrived on, so this replaces that socket; the connection
        // carrying this reply is not one of them and is served to the end.
        if (const auto encrypted = output.m_web_service.m_encrypted.asBool();
            encrypted != wasEncrypted)
        {
            if (string reason;
                m_controller->setControlServiceEncrypted(encrypted, reason))
            {
                // Named rather than implied: every later request has to go to the other scheme,
                // and a page that does not know that is a page that has stopped working.
                output.m_message = "The configuration interface is now served over " +
                                   String(encrypted ? "https" : "http") + ".";
            }
            else
            {
                output.m_service_restart_required = true;
                output.m_message = "The configuration interface could not change scheme: " + reason;
            }
        }

        // The IP allow list, applied to connections accepted from now on.
        if (const auto whitelist = output.m_web_service.m_whitelist.asString();
            whitelist != previousWhitelist)
        {
            if (string reason;
                !m_controller->setControlServiceWhitelist(whitelist, reason))
            {
                output.m_service_restart_required = true;
                output.m_message = "The interface IP white list could not be applied: " + reason;
            }
        }

        if (mutating)
        {
            auditEvent(user.m_username, "service.set", "web_service", authentication);
        }

        output.m_result.m_success = true;
    }
    catch (const sptk::HTTPException&) { throw; }
    catch (const Exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.message();
    }
    catch (const std::exception& e)
    {
        // Backstop: anything thrown here that is not an sptk::Exception would otherwise escape
        // the handler and leave the caller waiting for a response that never comes, rather than
        // showing the reason.
        output.m_result.m_success = false;
        output.m_result.m_description = e.what();
    }
}

namespace {
string settingsError(const std::exception& error, const CNodeSettings& values)
{
    string message = error.what();
    for (const auto& uri: {values.m_redis_uri.asString(), values.m_database_uri.asString()})
    {
        if (uri.empty()) continue;
        const string raw(uri.c_str()), hidden(UriSecret::hidden(uri).c_str());
        size_t at = 0;
        while ((at = message.find(raw, at)) != string::npos) { message.replace(at, raw.size(), hidden); at += hidden.size(); }
    }
    return message;
}

}

void ControlService::SettingsControl(const CSettingsControl& input, CSettingsControlResponse& output,
                                   HttpAuthentication* authentication)
{
    CNodeSettings values;
    try
    {
        std::set<std::string> permissions;
        CUser user;
        authenticate(authentication, user, permissions);
        requirePermission(user, permissions, "SettingsControl",
                          admin_permissions::edit_config, authentication);
        const auto settings = getSettings();
        const auto action = input.m_action.asString();
        if (action != "get" && action != "test" && action != "set") throw Exception("Unknown Settings action.");
        const bool mutating = action == "set";
        if (mutating)
        {
            auditPrepare();
        }
        if (action != "get")
        {
            if (settings->nodeSettingsStatus().first) throw Exception("A Settings update is already pending.");
            const auto previous = settings->nodeSettings(false);
            values = input.m_settings;
            values.m_redis_uri = UriSecret::restored(values.m_redis_uri.asString(), previous.m_redis_uri.asString());
            values.m_database_uri = UriSecret::restored(values.m_database_uri.asString(), previous.m_database_uri.asString());
            if (values.m_database_uri.asString().empty())
            {
                values.m_database_uri = DirectoryNames::sqliteUri(filesystem::path(settings->configurationPath()).replace_filename("xmq_users.db"));
            }
            if (!regex_match(string(values.m_node_name.asString()), regex(R"(^\w[\w.-]+$)")))
            {
                throw Exception("Node name must contain at least two letters, digits, underscores, dots or dashes.");
            }
            const String host = String(values.m_node_host.asString()).trim();
            if (host.empty() || host.find_first_of(":/ \t\r\n") != String::npos)
            {
                throw Exception("Enter a node hostname or IPv4 address without a port.");
            }
            values.m_node_host = host;
            const auto tcp = values.m_mqtt_port.asInteger(), tls = values.m_mqtt_ssl_port.asInteger(), web = values.m_web_service_port.asInteger();
            if (tcp < 1 || tcp > 65535 || tls < 1 || tls > 65535 || web < 1 || web > 65535 || tcp == tls || tcp == web || tls == web)
            {
                throw Exception("MQTT, MQTT+SSL and Web ports must be distinct numbers between 1 and 65535.");
            }
            const auto rawMode = values.m_persistence_mode.isNull() || values.m_persistence_mode.asString().empty()
                                     ? (values.m_redis_uri.asString().empty() ? String("none") : String("persistent"))
                                     : String(values.m_persistence_mode.asString()).trim().toLowerCase();
            if (rawMode != "none" && rawMode != "persistent" && rawMode != "durable")
            {
                throw Exception("Persistence mode '" + rawMode +
                                "' is not supported; use none, persistent or durable.");
            }
            values.m_persistence_mode = rawMode;
            if (rawMode == "none")
            {
                values.m_redis_uri = "";
                values.m_clean_start = false;
            }
            const auto persistenceUri = rawMode == "none" ? String() : String(values.m_redis_uri.asString()).trim();
            values.m_redis_uri = persistenceUri;
            const auto schemeOf = [](const String& uri) -> string
            {
                const auto separator = uri.find("://");
                if (separator == String::npos) return {};
                string scheme = uri.substr(0, separator);
                transform(scheme.begin(), scheme.end(), scheme.begin(),
                          [](const unsigned char c) { return static_cast<char>(tolower(c)); });
                return scheme;
            };
            const auto persistenceScheme = schemeOf(persistenceUri);
            const bool redisPersistence = persistenceScheme.empty() ||
                                          persistenceScheme == "redis" || persistenceScheme == "rediss";
            if (!persistenceUri.empty() && !redisPersistence &&
                persistenceScheme != "postgresql" && persistenceScheme != "postgres" &&
                persistenceScheme != "mysql" && persistenceScheme != "mariadb" &&
                persistenceScheme != "sqlite3" && persistenceScheme != "sqlite")
            {
                throw Exception("Persistence database URI scheme '" + persistenceScheme +
                                "' is not supported; use redis://, postgresql://, mysql:// or sqlite3://.");
            }
            if (rawMode != "none" && persistenceUri.empty())
            {
                throw Exception("Enter the persistence database connection details for " + string(rawMode) + " mode.");
            }
            if (rawMode == "durable" && !redisPersistence)
            {
                throw Exception("Durable persistence requires Redis; select Redis as the database type or use persistent mode.");
            }
            if (rawMode == "durable" && values.m_clean_start.asBool())
            {
                throw Exception("Durable mode requires clean_start=false.");
            }
            if (values.m_node_name.asString() != previous.m_node_name.asString() && values.m_redis_uri.asString() != previous.m_redis_uri.asString())
            {
                throw Exception("Change the node name and persistence database separately, so persisted sessions can be retained on rename.");
            }
            const auto id = settings->nodeIdentity();
            const bool clustered = previous.m_cluster_enabled.asBool();
            if (clustered && values.m_redis_uri.asString().empty()) throw Exception("Leave the cluster before disabling Redis.");
            if (clustered && !redisPersistence)
            {
                throw Exception("Cluster mode requires Redis persistence; leave the cluster before selecting a SQL persistence database.");
            }
            if (rawMode == "durable")
            {
                if (clustered) throw Exception("Durable mode is available only on a standalone broker.");
                if (ranges::any_of(settings->m_bridges, [](const auto& bridge) { return bridge.m_enabled.asBool(); }))
                    throw Exception("Durable mode does not support enabled bridges.");
            }
            if (!values.m_redis_uri.asString().empty() && redisPersistence)
            {
                const auto uri = URL(values.m_redis_uri.asString());
                if (uri.protocol() != "redis" && uri.protocol() != "rediss")
                    throw Exception("Redis persistence connection must use a redis:// or rediss:// URI.");
                const auto snapshot = redisStorage()->snapshotAt(uri, chrono::milliseconds(0));
                if (clustered && ranges::none_of(snapshot.m_members, [&](const auto& member) { return member.m_nodeId == id; }))
                {
                    throw Exception("The new Redis does not contain this node's cluster membership. Leave the cluster before changing to another storage.");
                }
                if (ranges::any_of(snapshot.m_members, [&](const auto& member) { return member.m_nodeId != id && member.m_name == values.m_node_name.asString(); }))
                {
                    throw Exception("Another cluster member already uses this node name.");
                }
            }
            auto pool = make_shared<DatabaseConnectionPool>(values.m_database_uri.asString(), 2);
            { const AutoDatabaseConnection connection(*pool); Query probe(connection.connection(), "SELECT 1"); probe.open(); probe.close(); }
            UserStore users(pool);
            const auto identity = authentication->getData()->findFirst("user");
            const auto administrator = users.findUser(identity->getString("username"));
            if (!administrator || !administrator->m_enabled || !PasswordHash::verify(identity->getString("password"), administrator->m_password))
            {
                throw Exception("The target accounts database must already contain your enabled administrator account with the same password. Use Initial Setup to initialize an empty database.");
            }
            const auto groups = users.groupsOfUser(administrator->m_id);
            if (ranges::none_of(groups, [](const auto& group) { return group.m_name == "Administrators"; }))
            {
                throw Exception("Your account is not an administrator in the target accounts database.");
            }
            if (clustered)
            {
                ClusterStore target(pool);
                const auto row = target.node(id);
                if (!row || !row->m_clusterEnabled || row->m_state == "Removed" || row->m_state == "Retired")
                {
                    throw Exception("The target accounts database is not this node's cluster configuration. Leave the cluster before changing databases.");
                }
            }
            if (action == "set")
            {
                settings->nodeSettingsStatus(true, "Settings update queued; MQTT will restart.");
                const auto facade = redisStorage();
                try
                {
                    const auto previousScheme = [](const String& uri) -> string
                    {
                        const auto separator = uri.find("://");
                        if (separator == String::npos) return {};
                        string scheme = uri.substr(0, separator);
                        transform(scheme.begin(), scheme.end(), scheme.begin(),
                                  [](const unsigned char c) { return static_cast<char>(tolower(c)); });
                        return scheme;
                    };
                    const bool previousIsRedis = previousScheme(previous.m_redis_uri.asString()) == "redis" ||
                                                 previousScheme(previous.m_redis_uri.asString()) == "rediss";
                    OSService::queueNodeTask(id, settings->userDatabaseUri(), [settings, values, previous, facade, previousIsRedis](IServerController& controller) {
                        std::function<void()> rollback;
                        string ns;
                        if (const auto server = controller.getServer(); server && server->getStorage()) ns = server->getStorage()->sessionNamespace();
                        bool moved = false;
                        try
                        {
                            controller.stopServing();
                            rollback = settings->saveNodeSettings(values);
                            if (previous.m_node_name.asString() != values.m_node_name.asString())
                            {
                                if (previousIsRedis && !previous.m_redis_uri.asString().empty())
                                    facade->moveNodeSessionSet(URL(previous.m_redis_uri.asString()), ns,
                                                               previous.m_node_name.asString().c_str(),
                                                               values.m_node_name.asString().c_str());
                                moved = previousIsRedis && !previous.m_redis_uri.asString().empty();
                            }
                            settings->loadConfiguration(settings->configurationPath());
                            string reason;
                            if (!controller.moveControlService(static_cast<uint16_t>(values.m_web_service_port.asInteger()), reason)) throw Exception(reason);
                            if (!controller.startServing(reason)) throw Exception(reason);
                            settings->nodeSettingsStatus(false, "Settings applied. MQTT restarted; other configuration and accounts were preserved.");
                        }
                        catch (const std::exception& error)
                        {
                            controller.stopServing();
                            string message = "Settings were not applied: " + settingsError(error, values);
                            try
                            {
                                if (rollback) rollback();
                                if (moved && previousIsRedis && !previous.m_redis_uri.asString().empty())
                                    facade->moveNodeSessionSet(URL(previous.m_redis_uri.asString()), ns,
                                                               values.m_node_name.asString().c_str(),
                                                               previous.m_node_name.asString().c_str());
                                settings->loadConfiguration(settings->configurationPath());
                                string reason;
                                const bool webRestored = controller.moveControlService(static_cast<uint16_t>(previous.m_web_service_port.asInteger()), reason);
                                const bool mqttRestored = controller.startServing(reason);
                                message += webRestored && mqttRestored ? " Previous settings restored." : " Recovery needs attention: " + reason;
                            }
                            catch (const std::exception& recovery) { message += " Recovery failed: " + settingsError(recovery, previous); }
                            settings->nodeSettingsStatus(false, message);
                        }
                    });
                }
                catch (...) { settings->nodeSettingsStatus(false, "Settings update could not be queued."); throw; }
            }
        }
        output.m_settings = action == "get" ? settings->nodeSettings() : values;
        output.m_settings.m_redis_uri = UriSecret::hidden(output.m_settings.m_redis_uri.asString());
        output.m_settings.m_database_uri = UriSecret::hidden(output.m_settings.m_database_uri.asString());
        const auto [pending, message] = settings->nodeSettingsStatus();
        output.m_pending = pending;
        output.m_message = action == "test" ? "Connections and administrator access verified. No settings were changed." : message;
        if (mutating)
        {
            auditEvent(user.m_username, "settings.set", std::string(values.m_node_name.asString().c_str()), authentication);
        }
        output.m_result.m_success = true;
    }
    catch (const std::exception& error) { output.m_result.m_success = false; output.m_result.m_description = settingsError(error, values); }
}

void ControlService::InitialSetupControl(const CInitialSetupControl& input, CInitialSetupControlResponse& output,
                                         HttpAuthentication*         authentication)
{
    try
    {
        std::set<std::string> permissions;
        CUser user;
        authenticate(authentication, user, permissions);
        requirePermission(user, permissions, "InitialSetupControl",
                          admin_permissions::edit_security, authentication);

        const auto settings = getSettings();
        const auto action = input.m_action.asString();
        const bool mutating = action == "set";
        if (mutating)
        {
            auditPrepare();
        }

        if (action == "get")
        {
            output.m_setup = settings->initialSetup();
            output.m_running = m_controller->isServing();
        }
        else if (action == "check-redis")
        {
            const auto port = input.m_redis_port.asInteger();
            if (String(input.m_redis_host.asString()).trim().empty())
            {
                throw Exception("Enter a Redis hostname to check its availability.");
            }
            if (port < 1 || port > 65535)
            {
                throw Exception("The Redis port must be between 1 and 65535.");
            }
            CInitialSetup probe;
            probe.m_redis_host = input.m_redis_host;
            probe.m_redis_port = input.m_redis_port;
            probe.m_redis_database = input.m_redis_database;
            probe.m_redis_username = input.m_redis_username;
            probe.m_redis_password = input.m_redis_password;
            requireReachableRedis(probe);
        }
        else if (action == "set")
        {
            const auto previousServicePort = settings->m_web_service.m_listener_port.asInteger();

            requireReachableRedis(input.m_setup);
            requireReachableDatabase(input.m_setup);
            settings->applyInitialSetup(input.m_setup);

            // Anything that went wrong after the configuration was written. Collected rather than
            // thrown, and collected rather than assigned: the interface and the server can each
            // fail on their own, and being told about only one of them is how the other gets
            // missed.
            Strings problems;

            // The interface is moved rather than left for a restart to pick up, so that the page
            // which just changed the port can send the browser straight to it. Only the accepting
            // socket changes, so this very request is still answered on the connection it arrived
            // on. A port that cannot be taken leaves the interface where it was, and says so.
            //
            // Asked for unconditionally rather than only when the port changed, because the
            // address can change without it: a first setup has just given the administrator a
            // password, and the interface stops answering on the loopback address alone. When
            // neither has changed this costs nothing - the listener compares both and returns.
            output.m_service_restart_required = false;
            const auto servicePort = settings->m_web_service.m_listener_port.asInteger();
            if (string reason;
                !m_controller->moveControlService(static_cast<uint16_t>(servicePort), reason))
            {
                const auto portChanged = servicePort != previousServicePort;
                output.m_service_restart_required = portChanged;
                problems.push_back(portChanged
                                       ? "The configuration interface could not move to port " +
                                             to_string(servicePort) + ": " + reason
                                       : "The configuration interface could not start accepting "
                                         "connections from the network: " + reason);
            }

            // Restarted rather than reconfigured in place: every listener, bridge, and storage
            // connection the old configuration built has to go, and building them again from
            // the new one is what the server does at startup anyway.
            m_controller->stopServing();
            if (string reason;
                !m_controller->startServing(reason))
            {
                problems.push_back(reason);
            }

            if (!problems.empty())
            {
                output.m_message = problems.join("\n");
            }

            // What is now configured, which is what was asked for: applyInitialSetup() either
            // applied all of it or threw and applied none of it. The password is not echoed -
            // the caller is the only party that knows it, and it has no business in a reply that
            // may be logged along the way.
            output.m_setup = input.m_setup;
            output.m_setup.m_admin_password.clear();
            output.m_setup.m_cluster_password.clear();
            output.m_setup.m_redis_password.clear();
            output.m_running = m_controller->isServing();
        }
        else
        {
            throw Exception("Unknown action: " + action);
        }

        if (mutating)
        {
            const std::string target(input.m_setup.m_node_name.asString().c_str());
            auditEvent(user.m_username, "initial_setup.set",
                       target.empty() ? std::string("this node") : target, authentication);
        }

        output.m_result.m_success = true;
    }
    catch (const sptk::HTTPException&) { throw; }
    catch (const Exception& e)
    {
        output.m_running = m_controller->isServing();
        output.m_result.m_success = false;
        output.m_result.m_description = e.message();
    }
    catch (const std::exception& e)
    {
        // Backstop: anything thrown here that is not an sptk::Exception would otherwise escape
        // the handler and leave the caller waiting for a response that never comes, rather than
        // showing the reason.
        output.m_running = m_controller->isServing();
        output.m_result.m_success = false;
        output.m_result.m_description = e.what();
    }
}

String ControlService::findBridgePassword(const int bridgeId) const
{
    String existingPassword;
    for (const auto& bridge: getSettings()->m_bridges)
    {
        if (bridge.m_id.asInteger() == bridgeId)
        {
            return bridge.m_password.asString();
        }
    }
    throw Exception("Can't find the bridge");
}

void ControlService::BridgeControl(const CBridgeControl& input, CBridgeControlResponse& output, HttpAuthentication* authentication)
{
    try
    {
        std::set<std::string> permissions;
        CUser user;
        authenticate(authentication, user, permissions);
        requirePermission(user, permissions, "BridgeControl",
                          admin_permissions::edit_config, authentication);

        const auto action = input.m_action.asString();
        const auto settings = getSettings();
        const bool mutating = action == "add" || action == "modify" || action == "remove" || action == "apply";
        if (mutating)
        {
            auditPrepare();
        }

        // Bridge definitions are saved whether or not MQTT is running; connecting to the peer is
        // what needs a server, and a stopped one connects what it finds configured when started.
        const auto runningServer = server();

        CBridge bridgeSettings(input.m_bridge);
        auto    bridgeId = bridgeSettings.m_id.asInteger();

        if (action == "add" || action == "modify")
        {
            if (const auto newPassword = bridgeSettings.m_password.asString();
                newPassword == "*****")
            {
                // The password is passed as all-stars, finding the existing password:
                bridgeSettings.m_password = findBridgePassword(bridgeId);
            }

            bridgeId = static_cast<int>(settings->bridgeControl(action, bridgeSettings));
            bridgeSettings.m_id = bridgeId;
            if (runningServer)
            {
                runningServer->cluster()->disconnectClusterNode(bridgeSettings.m_node_name.asString());
                runningServer->cluster()->connectClusterNode(bridgeSettings.m_node_name.asString());
            }
        }
        else if (action == "remove")
        {
            settings->bridgeControl(action, bridgeSettings);
            if (runningServer)
            {
                runningServer->cluster()->disconnectClusterNode(bridgeSettings.m_node_name.asString());
            }
        }
        else if (action == "list")
        {
            for (const auto& bridge: getSettings()->m_bridges)
            {
                CBridge bridgeInfo(bridge);
                bridgeInfo.m_password = "*****";
                output.m_list.push_back(bridgeInfo);
            }
        }
        else if (action == "apply")
        {
            // Adding or changing a bridge only writes the configuration; the connections are
            // built when the bridges are started. This rebuilds them from the configuration as
            // it now stands, so a change takes effect without restarting the server.
            if (const auto aServer = server())
            {
                aServer->restartBridges();
            }
        }
        if (mutating)
        {
            std::string target(bridgeSettings.m_node_name.asString().c_str());
            if (target.empty())
            {
                target = "bridge " + std::to_string(bridgeId);
            }
            auditEvent(user.m_username, "bridge." + action, target, authentication);
        }
        output.m_result.m_success = true;
    }
    catch (const sptk::HTTPException&) { throw; }
    catch (const Exception& e)
    {
        output.m_result.m_success = false;
        output.m_result.m_description = e.message();
    }
    catch (const std::exception& e)
    {
        // Backstop: BridgeManager reports rejections by throwing, and anything that is not an
        // sptk::Exception would otherwise escape this handler and leave the caller waiting for
        // a response that never arrives, instead of being shown the reason.
        output.m_result.m_success = false;
        output.m_result.m_description = e.what();
    }
}
