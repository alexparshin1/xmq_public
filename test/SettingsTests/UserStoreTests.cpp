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


#include "common/DirectoryNames.h"
#include "server/Settings/PasswordHash.h"
#include "server/Settings/UserManager.h"
#include "server/Settings/UserStore.h"
#include "server/Settings/Settings.h"
#include "server/Settings/ClusterStore.h"
#include "test/TestServers.h"
#include "test/TestTimeout.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <ranges>

using namespace std;
using namespace sptk;
using namespace xmq;

namespace {

/// Every database this build can reach, so the schema is proven where it will actually run rather
/// than only on the one that needs no server.
vector<pair<String, String>> reachableDatabases()
{
    vector<pair<String, String>> databases;

    const auto sqlite = filesystem::temp_directory_path() /
                        ("xmq_user_store_" + to_string(::getpid()) + ".db");
    test::removeQuietly(sqlite);
    databases.emplace_back("SQLite3", DirectoryNames::sqliteUri(sqlite));

    vector<pair<String, String>> candidates {
        {"PostgreSQL", TestServers::sharedDatabaseUri("dbhost_pg")}};

#if !defined(_WIN32) || !defined(_DEBUG)
    // Not in a Windows debug build. MySQL ships its Windows client library release-only, so calling
    // it from a debug build crosses two C runtimes with two heaps: the failed connection this probe
    // is supposed to swallow corrupts the heap instead, and the process dies with 0xC0000374 in
    // SetUpTestSuite - before a single test has run, taking the whole suite with it.
    //
    // Skipped rather than caught, because it cannot be caught: the damage is done inside the
    // driver, and the exception never arrives.
    candidates.emplace_back("MySQL", TestServers::sharedDatabaseUri("dbhost_mysql", "mysql"));
#endif

    for (const auto& [name, uri]: candidates)
    {
        try
        {
            DatabaseConnectionPool       pool(uri, 1);
            const AutoDatabaseConnection connection(pool);
            Query                        probe(connection.connection(), "SELECT 1");
            probe.open();
            probe.close();
            databases.emplace_back(name, uri);
        }
        catch (const Exception&)
        {
            // Not every developer's machine has one of these, and a schema test that cannot run is
            // not a schema test that failed.
        }
    }

    // Said out loud, because two of these are skipped when no server answers and a test that
    // quietly covered one database out of three would read exactly like one that covered all three.
    String covered;
    for (const auto& [name, uri]: databases)
    {
        covered += (covered.empty() ? "" : ", ") + name;
    }
    COUT("            Databases reached: " << covered << endl);

    return databases;
}

/// Nothing of an earlier run, so that "created" means created.
void dropEverything(DatabaseConnectionPool& pool)
{
    // xmq_node is the cluster's configuration, which a test in this suite can
    // leave behind: nodeSettingsUpdateAndRollbackOnlyTheirOwnSharedRow writes and reads that row.
    // Left in place, the next run inherits a node with somebody else's name, state and limits - and
    // a row from an older build carries whatever columns that build had.
    for (const auto* table: {"xmq_acl_rule", "xmq_cluster_credential", "xmq_user_to_user_group",
                             "xmq_user_group_permission", "xmq_user", "xmq_user_group", "xmq_extension_instance",
                             "xmq_store_version", "xmq_node"})
    {
        try
        {
            const AutoDatabaseConnection connection(pool);
            Query                        drop(connection.connection(), String("DROP TABLE ") + table);
            drop.exec();
        }
        catch (const Exception&)
        {
            // Not there, which is where this wanted to get to.
        }
    }
}

/**
 * @brief One schema per test, on every database that answers, and none left behind.
 *
 * The servers are shared - PostgreSQL and MySQL both live on the build host, alongside the Redis
 * the whole farm uses - so tables left lying about are somebody else's problem later. Probing is
 * done once for the suite because it is three connections; the schema is made fresh for each test
 * because a test that inherits another's rows is a test that passes for the wrong reason.
 */
class XMQ_UserStoreTests
    : public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        m_databases = reachableDatabases();
    }

    static void TearDownTestSuite()
    {
        for (const auto& [name, uri]: m_databases)
        {
            DatabaseConnectionPool pool(uri, 1);
            dropEverything(pool);
        }
        m_databases.clear();
    }

    void SetUp() override
    {
        ASSERT_FALSE(m_databases.empty()) << "no database answered, so nothing could be tested";

        for (const auto& [name, uri]: m_databases)
        {
            DatabaseConnectionPool pool(uri, 1);
            dropEverything(pool);
            UserStore(make_shared<DatabaseConnectionPool>(uri, 2)).createSchema();
        }
    }

    /// A store on one of the databases, with the schema already there.
    static UserStore storeOn(const String& uri)
    {
        return UserStore(make_shared<DatabaseConnectionPool>(uri, 2));
    }

    static std::vector<std::pair<String, String>> m_databases;
};

std::vector<std::pair<String, String>> XMQ_UserStoreTests::m_databases;

} // namespace

TEST_F(XMQ_UserStoreTests, clusterCredentialIsSharedAndMustMatchTheAccount)
{
    for (const auto& [name, uri]: m_databases)
    {
        SCOPED_TRACE(name);
        auto store = storeOn(uri);
        store.addUser({.m_username = "cluster", .m_password = PasswordHash::hash("First-Secret1", 1000)});
        EXPECT_THROW(store.setClusterSecret("Wrong-Secret1"), Exception);
        EXPECT_TRUE(store.clusterSecret().empty());
        store.setClusterSecret("First-Secret1");
        EXPECT_EQ("First-Secret1", storeOn(uri).clusterSecret());
        auto account = *store.findUser("cluster");
        account.m_password = PasswordHash::hash("Next-Secret1", 1000);
        store.updateUser(account);
        EXPECT_TRUE(storeOn(uri).clusterSecret().empty());
        store.setClusterSecret("Next-Secret1");
        EXPECT_EQ("Next-Secret1", storeOn(uri).clusterSecret());
        account.m_enabled = false;
        store.updateUser(account);
        EXPECT_TRUE(store.clusterSecret().empty());
    }
}

TEST_F(XMQ_UserStoreTests, setupInitializesBlankAdministratorAndClusterTogether)
{
    for (const auto& [name, uri]: m_databases)
    {
        SCOPED_TRACE(name);
        auto store = storeOn(uri);
        store.addUser({.m_username = "admin", .m_password = ""});
        store.addUser({.m_username = "cluster", .m_password = PasswordHash::hash("Generated-Secret1", 1000)});
        store.addUser({.m_username = "client", .m_password = PasswordHash::hash("Client-Secret1", 1000)});
        const auto client = *store.findUser("client");
        EXPECT_TRUE(store.checkSetupPasswords("Admin-Secret1", "Cluster-Secret1"));
        store.initializeSetupPasswords("Admin-Secret1", "Cluster-Secret1", 1000);
        EXPECT_TRUE(PasswordHash::verify("Admin-Secret1", store.findUser("admin")->m_password));
        EXPECT_TRUE(PasswordHash::verify("Cluster-Secret1", store.findUser("cluster")->m_password));
        EXPECT_EQ("Cluster-Secret1", store.clusterSecret());
        EXPECT_EQ(client.m_password, store.findUser("client")->m_password);
        const auto adminHash = store.findUser("admin")->m_password;
        const auto clusterHash = store.findUser("cluster")->m_password;
        EXPECT_FALSE(store.checkSetupPasswords("Admin-Secret1", "Cluster-Secret1"));
        EXPECT_THROW(store.checkSetupPasswords("Wrong-Secret1", "Cluster-Secret1"), Exception);
        EXPECT_THROW(store.initializeSetupPasswords("Later-Secret1", "Later-Secret1", 1000), Exception);
        EXPECT_EQ(adminHash, store.findUser("admin")->m_password);
        EXPECT_EQ(clusterHash, store.findUser("cluster")->m_password);
        auto disabled = *store.findUser("admin");
        disabled.m_password = "";
        disabled.m_enabled = false;
        store.updateUser(disabled);
        EXPECT_THROW(store.checkSetupPasswords("Admin-Secret1", "Cluster-Secret1"), Exception);
        EXPECT_THROW(store.initializeSetupPasswords("Admin-Secret1", "Cluster-Secret1", 1000), Exception);
        EXPECT_EQ(clusterHash, store.findUser("cluster")->m_password);
    }
}

TEST_F(XMQ_UserStoreTests, bootstrapPasswordFailureRollsBackBothAccounts)
{
    for (const auto& [name, uri]: m_databases)
    {
        SCOPED_TRACE(name);
        auto store = storeOn(uri);
        store.addUser({.m_username = "admin", .m_password = ""});
        store.addUser({.m_username = "cluster", .m_password = PasswordHash::hash("Generated-Secret1", 1000)});
        const auto original = store.findUser("cluster")->m_password;
        {
            DatabaseConnectionPool pool(uri, 1);
            const AutoDatabaseConnection connection(pool);
            Query drop(connection.connection(), "DROP TABLE xmq_cluster_credential");
            drop.exec();
        }
        EXPECT_THROW(store.initializeSetupPasswords("Admin-Secret1", "Cluster-Secret1", 1000), Exception);
        EXPECT_TRUE(store.findUser("admin")->m_password.empty());
        EXPECT_EQ(original, store.findUser("cluster")->m_password);
    }
}

TEST_F(XMQ_UserStoreTests, initialSetupDoesNotResetExistingSharedAccounts)
{
    for (const auto& [name, uri]: m_databases)
    {
        if (uri.toLowerCase().starts_with("sqlite")) continue;
        SCOPED_TRACE(name);
        auto store = storeOn(uri);
        store.addUser({.m_username = "admin", .m_password = PasswordHash::hash("Admin-Secret1", 1000)});
        store.addUser({.m_username = "cluster", .m_password = PasswordHash::hash("Cluster-Secret1", 1000)});
        const auto admin = *store.findUser("admin");
        const auto cluster = *store.findUser("cluster");
        CInitialSetup setup;
        setup.m_admin_password = "Admin-Secret1";
        setup.m_cluster_password = "Wrong-Secret1";
        setup.m_database_uri = uri;
        setup.m_node_name = "setup-node";
        setup.m_mqtt_port = 1883;
        setup.m_mqtt_ssl_port = 8883;
        setup.m_web_service_port = 18883;
        setup.m_redis_host = "localhost";
        setup.m_redis_port = 6379;
        Settings settings;
        // A bad shared password must be rejected before even loading the template.
        try
        {
            settings.applyInitialSetup(setup, "/no-such-template");
            FAIL() << "An incorrect shared cluster password was accepted";
        }
        catch (const Exception& error)
        {
            EXPECT_NE(String::npos, String(error.what()).find("existing cluster password"));
        }
        EXPECT_EQ(admin.m_password, store.findUser("admin")->m_password);
        EXPECT_EQ(cluster.m_password, store.findUser("cluster")->m_password);
        EXPECT_TRUE(store.clusterSecret().empty());

        const auto directory = filesystem::temp_directory_path() /
            ("xmq_shared_setup_" + to_string(::getpid()) + name);
        filesystem::create_directories(directory);
        struct RestoreCertificates {
            filesystem::path previous;
            ~RestoreCertificates() { DirectoryNames::setCertsDirectory(previous); }
        } restore {DirectoryNames::certsDirectory()};
        DirectoryNames::setCertsDirectory(directory / "certs");
        const auto configuration = directory / "node.conf";
        Settings::createConfiguration(configuration, directory / "missing-template");
        setup.m_cluster_password = "Cluster-Secret1";
        settings.applyInitialSetup(setup, configuration);
        EXPECT_EQ(admin.m_password, store.findUser("admin")->m_password);
        EXPECT_EQ(cluster.m_password, store.findUser("cluster")->m_password);
        EXPECT_EQ("Cluster-Secret1", store.clusterSecret());
        EXPECT_EQ("Cluster-Secret1", settings.clusterPassword());

        // Reproduce an accounts store seeded by first startup: admin has no
        // password and cluster has a generated verifier nobody typed in Setup.
        auto bootstrapAdmin = *store.findUser("admin");
        bootstrapAdmin.m_password = "";
        store.updateUser(bootstrapAdmin);
        auto bootstrapCluster = *store.findUser("cluster");
        bootstrapCluster.m_password = PasswordHash::hash("Generated-Secret1", 1000);
        store.updateUser(bootstrapCluster);
        store.addUser({.m_username = "retained-client", .m_password = PasswordHash::hash("Client-Secret1", 1000)});
        settings.applyInitialSetup(setup, configuration);
        EXPECT_TRUE(settings.userManager().authenticate("admin", "Admin-Secret1"));
        EXPECT_TRUE(settings.userManager().isAdministrator("admin"));
        EXPECT_TRUE(settings.userManager().authenticate("cluster", "Cluster-Secret1"));
        EXPECT_TRUE(store.findUser("retained-client").has_value());
        EXPECT_EQ("Cluster-Secret1", settings.clusterPassword());
    }
}

TEST_F(XMQ_UserStoreTests, nodeSettingsUpdateAndRollbackOnlyTheirOwnSharedRow)
{
    for (const auto& [name, uri]: m_databases)
    {
        if (uri.toLowerCase().starts_with("sqlite")) continue;
        SCOPED_TRACE(name);
        auto users = storeOn(uri);
        users.addUser({.m_username = "admin", .m_password = PasswordHash::hash("Admin-Secret1", 1000)});
        users.addUser({.m_username = "cluster", .m_password = PasswordHash::hash("Cluster-Secret1", 1000)});
        users.setClusterSecret("Cluster-Secret1");
        const auto adminHash = users.findUser("admin")->m_password;
        const auto directory = filesystem::temp_directory_path() / ("xmq_node_edit_" + to_string(::getpid()) + name);
        filesystem::create_directories(directory);
        const auto path = directory / "node.conf";
        test::removeQuietly(path);
        Settings::createConfiguration(path, directory / "missing-template");
        Buffer bytes;
        bytes.loadFromFile(path);
        xdoc::Document document;
        document.load(String(bytes));
        const String originalName = "edit-" + to_string(::getpid()) + name;
        document.root()->findFirst("cluster")->findFirst("this_node")->set("node_name", originalName);
        document.exportTo(xdoc::DataFormat::JSON, bytes, true);
        bytes.saveToFile(path);
        Settings settings;
        settings.loadConfiguration(path);
        settings.setAccountDatabaseUri(uri);
        settings.loadConfiguration(path);
        ClusterStore store(settings.accountsPool());
        const auto id = settings.nodeIdentity();
        struct Cleanup { ClusterStore& store; String id; ~Cleanup() { try { store.removeNode(id); } catch (...) {} } } cleanup {store, id};
        auto values = settings.nodeSettings(false);
        values.m_node_name = originalName + "-new";
        values.m_node_host = "new-host";
        auto rollback = settings.saveNodeSettings(values);
        settings.loadConfiguration(path);
        EXPECT_EQ(originalName + "-new", store.node(id)->m_name);
        EXPECT_EQ("new-host:8883", store.node(id)->m_hostPort);
        EXPECT_EQ(adminHash, users.findUser("admin")->m_password);
        rollback();
        settings.loadConfiguration(path);
        EXPECT_EQ(originalName, store.node(id)->m_name);
        EXPECT_EQ(originalName, settings.nodeSettings().m_node_name.asString());
        EXPECT_EQ(adminHash, users.findUser("admin")->m_password);
    }
}

TEST_F(XMQ_UserStoreTests, createsItsSchemaOnEveryDatabaseWeSupport)
{
    for (const auto& [name, uri]: m_databases)
    {
        auto store = storeOn(uri);

        EXPECT_EQ(1, store.version()) << name << ": a fresh store starts at version 1";

        // Called at every start, so it has to be safe to call when everything is already there.
        EXPECT_NO_THROW(store.createSchema()) << name << ": creating twice must be harmless";
    }
}

TEST_F(XMQ_UserStoreTests, aclRulesHaveOneIdentityAndAreReplacedAtomically)
{
    for (const auto& [name, uri]: m_databases)
    {
        SCOPED_TRACE(name);
        auto store = storeOn(uri);

        const auto first = store.addAclRule({.m_groupName = "user:sensor-1",
                                             .m_action = "publish",
                                             .m_deny = false,
                                             .m_filter = "site/sensor-1/telemetry/#",
                                             .m_source = "mosquitto",
                                             .m_sourceRef = "acl:5"});
        ASSERT_GT(first, 0);

        // The same canonical rule from another source is the same rule, not a second one.
        const auto again = store.addAclRule({.m_groupName = "user:sensor-1",
                                             .m_action = "publish",
                                             .m_deny = false,
                                             .m_filter = "site/sensor-1/telemetry/#",
                                             .m_source = "dynamic-security",
                                             .m_sourceRef = "dynsec:1"});
        EXPECT_EQ(first, again);
        auto rules = store.aclRules();
        ASSERT_EQ(1U, rules.size());
        EXPECT_EQ("dynamic-security", rules.front().m_source);

        store.addAclRule({.m_groupName = "user:sensor-1",
                          .m_action = "subscribe",
                          .m_deny = true,
                          .m_filter = "site/sensor-1/telemetry/secret/#",
                          .m_source = "manual"});
        EXPECT_EQ(2U, store.aclRules().size());

        store.replaceAclRules({UserStore::AclRule {.m_groupName = "user:admin",
                                                   .m_action = "publish",
                                                   .m_deny = false,
                                                   .m_filter = "#",
                                                   .m_source = "manual"}});
        rules = store.aclRules();
        ASSERT_EQ(1U, rules.size());
        EXPECT_EQ("user:admin", rules.front().m_groupName);
        EXPECT_EQ("#", rules.front().m_filter);

        store.removeAclRule(rules.front().m_id);
        EXPECT_TRUE(store.aclRules().empty());
    }
}

TEST_F(XMQ_UserStoreTests, refreshingOneChangedUserRemovesAndRecreatesItInTheLocalCache)
{
    for (const auto& [name, uri]: m_databases)
    {
        SCOPED_TRACE(name);
        auto pool = make_shared<DatabaseConnectionPool>(uri, 2);
        auto store = make_shared<UserStore>(pool);

        const auto originalId = store->addUser({.m_username = "delta-user",
                                                .m_password = PasswordHash::hash("Original-Password1", 1000)});
        ASSERT_GT(originalId, 0);

        UserManager manager([] {});
        manager.useStore(store);
        ASSERT_TRUE(manager.authenticate("delta-user", "Original-Password1"));

        // A different node changes the shared SQL row. Refreshing the username updates this
        // manager's list and authentication cache without reloading every account.
        auto updated = store->findUser("delta-user");
        ASSERT_TRUE(updated);
        updated->m_password = PasswordHash::hash("Updated-Password1", 1000);
        store->updateUser(*updated);
        manager.refreshUser("delta-user");
        EXPECT_FALSE(manager.authenticate("delta-user", "Original-Password1"));
        EXPECT_TRUE(manager.authenticate("delta-user", "Updated-Password1"));

        // Removing it from the shared store must also remove it from the peer's cached list and
        // authentication map.
        store->removeUser(originalId);
        manager.refreshUser("delta-user");
        EXPECT_FALSE(manager.authenticate("delta-user", "Updated-Password1"));
        const auto afterDelete = manager.getUsers(".*", true);
        EXPECT_TRUE(ranges::none_of(afterDelete, [](const CUser& user)
                                    { return user.m_username.asString() == "delta-user"; }));

        // Reusing the name creates a new database row. The next refresh replaces the deleted
        // cache entry, and only the new password authenticates.
        const auto replacementId = store->addUser({.m_username = "delta-user",
                                                   .m_password = PasswordHash::hash("Replacement-Password1", 1000)});
        ASSERT_GT(replacementId, 0);
        EXPECT_NE(originalId, replacementId);
        manager.refreshUser("delta-user");
        EXPECT_FALSE(manager.authenticate("delta-user", "Updated-Password1"));
        EXPECT_TRUE(manager.authenticate("delta-user", "Replacement-Password1"));

        const auto afterRecreate = manager.getUsers(".*", true);
        const auto matches = ranges::count_if(afterRecreate, [](const CUser& user)
                                              { return user.m_username.asString() == "delta-user"; });
        EXPECT_EQ(1, matches);
        for (const auto& user: afterRecreate)
        {
            if (user.m_username.asString() == "delta-user")
            {
                EXPECT_EQ(replacementId, user.m_id.asInt64());
            }
        }
    }
}

// The point of declaring foreign keys is that they are enforced, and both SQLite and MySQL have a
// way of accepting the declaration and enforcing nothing - SQLite until its pragma is set, MySQL
// whenever the constraint is written inside a column rather than beside it. Neither says so.
TEST_F(XMQ_UserStoreTests, membershipCannotPointAtAccountsThatDoNotExist)
{
    for (const auto& [name, uri]: m_databases)
    {
        DatabaseConnectionPool       pool(uri, 2);
        const AutoDatabaseConnection connection(pool);
        Query orphan(connection.connection(),
                     "INSERT INTO xmq_user_to_user_group (user_id, user_group_id) VALUES (4242, 4343)");

        EXPECT_THROW(orphan.exec(), Exception)
            << name << ": a membership row was accepted for a user and a group that do not exist";
    }
}

namespace {

// A users file as an older broker wrote one: the password inside a JWT, in the open.
filesystem::path writeLegacyUsersFile(const vector<tuple<String, String, bool>>& accounts)
{
    const auto path = filesystem::temp_directory_path() /
                      ("xmq_users_" + to_string(::getpid()) + ".conf");

    String json = R"({"users":[)";
    auto   id = 1;
    for (const auto& [username, password, admin]: accounts)
    {
        if (id > 1)
        {
            json += ",";
        }
        json += R"({"id":)" + to_string(id) + R"(,"username":")" + username + R"(","password":")" +
                UserManager::makeUserToken(username.c_str(), password.c_str(), "", "", DateTime()) +
                R"(","is_enabled":true,"is_admin":)" + (admin ? "true" : "false") + "}";
        ++id;
    }
    json += "]}";

    Buffer(json).saveToFile(path);
    return path;
}

} // namespace

// The first thing a broker does with a database: create it empty, and bring across whatever
// accounts the old file holds. The file is where the passwords are still readable, so this is the
// one moment a real verifier can be computed for an existing account without asking its owner for
// a new password.
TEST_F(XMQ_UserStoreTests, importsTheAccountsOfAnOldUsersFile)
{
    const auto usersFile = writeLegacyUsersFile({{"admin", "admin-secret", true},
                                                 {"cluster", "cluster-secret", false}});

    for (const auto& [name, uri]: m_databases)
    {
        auto store = storeOn(uri);
        ASSERT_TRUE(store.users().empty()) << name << ": the store should start empty";

        EXPECT_EQ(2U, store.importUsersFrom(usersFile, 1000)) << name;

        const auto admin = store.findUser("admin");
        ASSERT_TRUE(admin) << name << ": admin was not imported";
        // Being an administrator is a membership now, and the migration puts the accounts that
        // were administrators into the group.
        const auto adminGroups = store.groupsOfUser(admin->m_id);
        EXPECT_EQ(2U, adminGroups.size()) << name << ": admin should be in Default and Administrators";
        EXPECT_TRUE(admin->m_enabled) << name;

        // The password came across, and what is stored is no longer the password.
        EXPECT_TRUE(PasswordHash::verify("admin-secret", admin->m_password))
            << name << ": the migrated password does not verify";
        EXPECT_TRUE(PasswordHash::isHashed(admin->m_password))
            << name << ": something other than a verifier was stored";
        EXPECT_EQ(String::npos, admin->m_password.find("admin-secret"))
            << name << ": the password itself survived into the database";

        const auto cluster = store.findUser("cluster");
        ASSERT_TRUE(cluster) << name;
        const auto clusterGroups = store.groupsOfUser(cluster->m_id);
        ASSERT_EQ(1U, clusterGroups.size()) << name << ": an ordinary account joined more than Default";
        EXPECT_EQ("Default", clusterGroups[0].m_name)
            << name << ": an ordinary account gained administrator rights";

        // Run twice, as a broker that restarts does. Nothing is added and nothing is overwritten:
        // the file stops being the authority the moment its accounts are in the database.
        EXPECT_EQ(0U, store.importUsersFrom(usersFile, 1000)) << name << ": imported twice";
        EXPECT_EQ(2U, store.users().size()) << name;
    }

    test::removeQuietly(usersFile);
}

// No file is the ordinary case - a fresh installation - and not something to fail on.
TEST_F(XMQ_UserStoreTests, aMissingUsersFileIsNotAnError)
{
    auto store = storeOn(m_databases.front().second);

    EXPECT_EQ(0U, store.importUsersFrom("/nonexistent/xmq_users.conf", 1000));
    EXPECT_TRUE(store.users().empty());
}

// Membership is read from both ends - everything one account belongs to, and everyone in one
// group - and an account belongs to as many groups as it is put in. One group per account was the
// alternative considered and rejected: LDAP puts people in several, and LDAP is why authentication
// is becoming an extension.
TEST_F(XMQ_UserStoreTests, anAccountBelongsToEveryGroupItIsPutIn)
{
    for (const auto& [name, uri]: m_databases)
    {
        auto store = storeOn(uri);

        const auto alice = store.addUser({.m_username = "alice", .m_password = "x"});
        const auto bob = store.addUser({.m_username = "bob", .m_password = "x"});
        const auto operators = store.addGroup({.m_name = "operators"});
        const auto auditors = store.addGroup({.m_name = "auditors"});

        store.addUserToGroup(alice, operators);
        store.addUserToGroup(alice, auditors);
        store.addUserToGroup(bob, operators);

        const auto aliceGroups = store.groupsOfUser(alice);
        ASSERT_EQ(2U, aliceGroups.size()) << name;
        EXPECT_EQ("auditors", aliceGroups[0].m_name) << name << ": groups come back by name";
        EXPECT_EQ("operators", aliceGroups[1].m_name) << name;

        EXPECT_EQ(1U, store.groupsOfUser(bob).size()) << name;
        EXPECT_EQ(2U, store.usersInGroup(operators).size()) << name;
        EXPECT_EQ(1U, store.usersInGroup(auditors).size()) << name;

        // Saying it twice changes nothing. An interface that sends an account's whole membership
        // on every save would otherwise fail on the rows that had not changed.
        store.addUserToGroup(alice, operators);
        EXPECT_EQ(2U, store.groupsOfUser(alice).size()) << name << ": a membership was duplicated";

        store.removeUserFromGroup(alice, operators);
        EXPECT_EQ(1U, store.groupsOfUser(alice).size()) << name;
        store.removeUserFromGroup(alice, operators);
        EXPECT_EQ(1U, store.groupsOfUser(alice).size()) << name << ": removing twice is not an error";
    }
}

// The account and its memberships can be written in one call, updated together, and replaced
// atomically on every database the store supports.
TEST_F(XMQ_UserStoreTests, accountAndMembershipAreWrittenInOneTransaction)
{
    for (const auto& [name, uri]: m_databases)
    {
        SCOPED_TRACE(name);
        auto store = storeOn(uri);

        const auto operators = store.addGroup({.m_name = "operators"});
        const auto auditors = store.addGroup({.m_name = "auditors"});
        const auto userId = store.addUserWithGroups(
            {.m_username = "atomic-user", .m_password = "first-verifier", .m_enabled = true},
            {operators, auditors});
        ASSERT_GT(userId, 0);

        EXPECT_EQ(2U, store.groupsOfUser(userId).size());
        auto user = *store.findUser("atomic-user");
        user.m_password = "second-verifier";
        user.m_enabled = false;
        store.updateUserWithGroups(user, {auditors});

        const auto updated = *store.findUser("atomic-user");
        EXPECT_EQ("second-verifier", updated.m_password);
        EXPECT_FALSE(updated.m_enabled);
        const auto remaining = store.groupsOfUser(userId);
        ASSERT_EQ(1U, remaining.size());
        EXPECT_EQ("auditors", remaining.front().m_name);

        store.setUserGroups(userId, {operators});
        const auto replaced = store.groupsOfUser(userId);
        ASSERT_EQ(1U, replaced.size());
        EXPECT_EQ("operators", replaced.front().m_name);

        store.setUserGroups(userId, {});
        EXPECT_TRUE(store.groupsOfUser(userId).empty());
    }
}

// The cascades the schema declares, exercised rather than trusted. A membership row that outlives
// what it points at would be read as somebody being in a group that no longer exists, and
// permissions are not a place for rows nobody can account for.
TEST_F(XMQ_UserStoreTests, deletingAnAccountOrAGroupTakesItsMembershipsWithIt)
{
    for (const auto& [name, uri]: m_databases)
    {
        auto store = storeOn(uri);

        const auto user = store.addUser({.m_username = "temporary", .m_password = "x"});
        const auto keptUser = store.addUser({.m_username = "kept", .m_password = "x"});
        const auto group = store.addGroup({.m_name = "temporary-group"});
        const auto keptGroup = store.addGroup({.m_name = "kept-group"});

        store.addUserToGroup(user, group);
        store.addUserToGroup(user, keptGroup);
        store.addUserToGroup(keptUser, group);

        store.removeUser(user);
        EXPECT_FALSE(store.findUser("temporary")) << name;
        EXPECT_EQ(1U, store.usersInGroup(group).size())
            << name << ": a membership survived the account it belonged to";
        EXPECT_EQ(0U, store.usersInGroup(keptGroup).size()) << name;

        store.removeGroup(group);
        EXPECT_FALSE(store.findGroup("temporary-group")) << name;
        EXPECT_TRUE(store.findUser("kept")) << name << ": deleting a group deleted an account";
        EXPECT_EQ(0U, store.groupsOfUser(keptUser).size())
            << name << ": a membership survived the group it was in";
    }
}

// Both names are unique, and the database is what says so - not code that looks first and is then
// overtaken by another node doing the same.
TEST_F(XMQ_UserStoreTests, namesAreUnique)
{
    for (const auto& [name, uri]: m_databases)
    {
        auto store = storeOn(uri);

        store.addUser({.m_username = "only-one", .m_password = "x"});
        EXPECT_THROW(store.addUser({.m_username = "only-one", .m_password = "y"}), Exception)
            << name << ": a second account took an existing username";

        store.addGroup({.m_name = "only-group"});
        EXPECT_THROW(store.addGroup({.m_name = "only-group"}), Exception)
            << name << ": a second group took an existing name";
    }
}

// The one secret that has to survive the migration readable. Every node presents the 'cluster'
// account's password to its peers, so it moves into the configuration, while the account itself
// keeps a verifier like every other - presenting a secret and checking one being different needs.
TEST_F(XMQ_UserStoreTests, theClusterPasswordCanStillBeReadWhileTheFileExists)
{
    const auto usersFile = writeLegacyUsersFile({{"admin", "admin-secret", true},
                                                 {"cluster", "shared-between-nodes", false}});

    const auto password = UserStore::legacyPasswordFrom(usersFile, "cluster");
    ASSERT_TRUE(password) << "the cluster secret could not be read out of the old file";
    EXPECT_EQ("shared-between-nodes", *password);

    EXPECT_FALSE(UserStore::legacyPasswordFrom(usersFile, "nobody"))
        << "an account that is not there must not answer with somebody else's password";
    EXPECT_FALSE(UserStore::legacyPasswordFrom("/nonexistent/xmq_users.conf", "cluster"));

    // And after the migration it is a verifier like the rest: readable no longer.
    auto store = storeOn(m_databases.front().second);
    store.importUsersFrom(usersFile, 1000);

    const auto cluster = store.findUser("cluster");
    ASSERT_TRUE(cluster);
    EXPECT_TRUE(PasswordHash::isHashed(cluster->m_password));
    EXPECT_EQ(String::npos, cluster->m_password.find("shared-between-nodes"));
    EXPECT_TRUE(PasswordHash::verify("shared-between-nodes", cluster->m_password))
        << "peers could no longer be checked against it";

    test::removeQuietly(usersFile);
}

// The first-start administrator has no password at all, and that has to survive being written and
// read back - it is the state the setup door depends on.
TEST_F(XMQ_UserStoreTests, anAccountWithNoPasswordSurvivesTheRoundTrip)
{
    for (const auto& [name, uri]: m_databases)
    {
        auto store = storeOn(uri);
        store.addUser({.m_username = "no-password-yet", .m_password = ""});

        const auto read = store.findUser("no-password-yet");
        ASSERT_TRUE(read) << name;
        EXPECT_TRUE(read->m_password.empty()) << name << ": an empty password came back as something";

        const auto all = store.users();
        ASSERT_EQ(1U, all.size()) << name;
        EXPECT_TRUE(all[0].m_password.empty()) << name;

        // And beside an account that does have one, which is how a real installation looks: the
        // administrator with no password yet, and the cluster account with one.
        store.addUser({.m_username = "with-password",
                       .m_password = PasswordHash::hash("something", 1000)});

        const auto both = store.users();
        ASSERT_EQ(2U, both.size()) << name;
        EXPECT_TRUE(both[0].m_password.empty()) << name << ": rows came back mixed up";
        EXPECT_FALSE(both[1].m_password.empty()) << name;
    }
}

// The version is what a running node polls to learn that another node - or a command-line
// `--set-password`, which is not a node at all - changed an account. A change that leaves it where
// it was is a change every other node keeps serving the old password for, until each of them is
// restarted. That is exactly what happened on a Windows cluster: the password was set in the shared
// database, the nodes went on refusing it, and only a restart of both made it take effect.
TEST_F(XMQ_UserStoreTests, everyChangeRaisesTheVersionOtherNodesPoll)
{
    for (const auto& [name, uri]: m_databases)
    {
        SCOPED_TRACE(name);
        auto store = storeOn(uri);

        auto version = store.version();
        EXPECT_EQ(1, version) << name << ": a fresh store starts at version 1";

        const auto userId = store.addUser({.m_username = "version-user",
                                           .m_password = PasswordHash::hash("Version-Password1", 1000)});
        ASSERT_GT(userId, 0);
        EXPECT_GT(store.version(), version) << name << ": adding an account";
        version = store.version();

        auto user = store.findUser("version-user");
        ASSERT_TRUE(user);
        user->m_password = PasswordHash::hash("Version-Password2", 1000);
        store.updateUser(*user);
        EXPECT_GT(store.version(), version) << name << ": changing an account's password";
        version = store.version();

        auto group = store.addGroup({.m_name = "version-group"});
        EXPECT_GT(store.version(), version) << name << ": adding a group";
        version = store.version();

        store.addUserToGroup(userId, group);
        EXPECT_GT(store.version(), version) << name << ": adding a membership";
        version = store.version();

        store.removeUserFromGroup(userId, group);
        EXPECT_GT(store.version(), version) << name << ": removing a membership";
        version = store.version();

        store.removeUser(userId);
        EXPECT_GT(store.version(), version) << name << ": removing an account";
        version = store.version();

        store.removeGroup(group);
        EXPECT_GT(store.version(), version) << name << ": removing a group";
    }
}

/**
 * The migration from another broker is one transaction: a database that keeps the accounts but
 * loses the rules, or the other way round, leaves a broker nobody chose. The trigger is the failure
 * a real database would produce halfway through, made deterministic.
 */
TEST(XMQ_UserStoreAtomicImport, rollsBackAccountsWhenARulesWriteFails)
{
    const auto file = test::uniqueTestPath("xmq_atomic_import", ".db");
    test::removeQuietly(file);
    const auto pool = make_shared<DatabaseConnectionPool>(DirectoryNames::sqliteUri(file), 2);
    UserStore  store(pool);
    store.createSchema();

    {
        const AutoDatabaseConnection connection(*pool);
        Query trigger(connection.connection(),
                      "CREATE TRIGGER fail_acl BEFORE INSERT ON xmq_acl_rule "
                      "WHEN NEW.topic_filter = 'boom/#' "
                      "BEGIN SELECT RAISE(ABORT, 'boom'); END");
        trigger.exec();
    }

    const String username = "atomic-" + to_string(::getpid());
    const vector<UserStore::ImportAccount> accounts {
        {.m_username = username,
         .m_password = PasswordHash::hash("Atomic12!", 1000),
         .m_enabled = true}};
    const vector<UserStore::AclRule> rules {
        {.m_groupName = "user:" + username, .m_action = "publish", .m_deny = false,
         .m_filter = "boom/#", .m_source = "import", .m_order = 2000000}};

    EXPECT_THROW(store.importAccountsAndRules(accounts, rules, true, true, true), Exception);

    EXPECT_FALSE(store.findUser(username)) << "the account outlived the failed transaction";
    EXPECT_TRUE(store.aclRules().empty());
    EXPECT_FALSE(store.defaultDeny());
    test::removeQuietly(file);
}

// Group permissions persist with the group, come back with every membership query, can be
// replaced as one atomic update, and disappear when the group is removed.
TEST_F(XMQ_UserStoreTests, groupPermissionsSurviveAndAreReplacedAtomically)
{
    for (const auto& [name, uri]: m_databases)
    {
        SCOPED_TRACE(name);
        auto store = storeOn(uri);

        UserStore::Group group;
        group.m_name = "operators";
        group.m_permissions = {"read_state", "edit_config"};
        group.m_updatedBy = "test";
        const auto groupId = store.addGroup(group);
        ASSERT_GT(groupId, 0);

        const auto found = store.findGroup("operators");
        ASSERT_TRUE(found);
        EXPECT_EQ((std::set<std::string>{"edit_config", "read_state"}), found->m_permissions);

        const auto userId = store.addUser({.m_username = "permission-user", .m_password = "x"});
        store.addUserToGroup(userId, groupId);
        const auto memberGroups = store.groupsOfUser(userId);
        ASSERT_EQ(1U, memberGroups.size());
        EXPECT_EQ((std::set<std::string>{"edit_config", "read_state"}), memberGroups[0].m_permissions);

        auto updated = *store.findGroup("operators");
        updated.m_permissions = {"read_state"};
        updated.m_updatedBy = "test-update";
        store.setGroupPermissions(updated);

        const auto replaced = store.findGroup("operators");
        ASSERT_TRUE(replaced);
        EXPECT_EQ((std::set<std::string>{"read_state"}), replaced->m_permissions);
        EXPECT_GT(replaced->m_revision, updated.m_revision - 1);

        store.removeGroup(groupId);
        EXPECT_FALSE(store.findGroup("operators"));
        const auto recreatedId = store.addGroup({.m_name = "operators", .m_updatedBy = "test"});
        const auto recreated = store.findGroup("operators");
        ASSERT_TRUE(recreated);
        EXPECT_TRUE(recreated->m_permissions.empty())
            << name << ": removed group permissions survived";
        (void) recreatedId;
    }
}
