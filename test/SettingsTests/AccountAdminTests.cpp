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

#include "server/Settings/AccountAdmin.h"
#include "server/Settings/Settings.h"

#include <gtest/gtest.h>

#include <filesystem>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

using namespace std;
using namespace sptk;
using namespace xmq;

namespace {

String configurationText()
{
    return R"({
        "connections": {
            "listener": [{"id": 1, "name": "Default", "protocol": "MQTT", "bind_ip": "127.0.0.1",
                          "port": 18887, "threads": 1, "enable": true}],
            "ssl_keys": {"cafile": "", "keyfile": "", "certfile": "", "verify_depth": 0}
        },
        "server_limits": {"send_threads": 1, "receive_threads": 1, "max_topic_alias": 8},
        "queue_limits": {"max_size": 128, "max_inflight_messages": 16},
        "authentication": {"allow_anonymous": false},
        "persistence": {"redis_uri": "", "enabled": false},
        "logging": {"log_to": "xmq_server.log", "min_log_level": "INFO", "log_level": {
            "ack": "INFO", "connect": "INFO", "disconnect": "INFO", "publish": "INFO",
            "subscribe": "INFO", "unsubscribe": "INFO", "server_connections": "INFO",
            "server_events": "INFO", "cluster_connections": "INFO", "cluster_events": "INFO"}},
        "web_service": {"listener_port": 0},
        "cluster": {"this_node": {"node_name": "accounts-node", "host_port": "localhost:18887"}}
    })";
}

int processId()
{
#ifdef _WIN32
    return _getpid();
#else
    return ::getpid();
#endif
}

/// A directory of its own per test: the accounts are a SQLite file beside the configuration, so two
/// tests sharing one directory would share the accounts as well.
filesystem::path testDirectory(const String& name)
{
    const auto directory = filesystem::temp_directory_path() /
                           ("xmq_accounts_" + string(name.c_str()) + "_" + to_string(processId()));
    filesystem::remove_all(directory);
    filesystem::create_directories(directory);
    return directory;
}

filesystem::path writeConfiguration(const filesystem::path& directory)
{
    const auto path = directory / "xmq_server.conf";
    Buffer(configurationText()).saveToFile(path);
    return path;
}

constexpr auto goodPassword = "Alice-pass-1";

} // namespace

TEST(XMQ_AccountAdmin, createsChangesListsAndRemoves)
{
    const auto directory = testDirectory("crud");
    const auto config = writeConfiguration(directory);

    AccountAdmin admin(config, {});
    const auto   before = admin.usernames();
    EXPECT_EQ(before.end(), std::find(before.begin(), before.end(), "alice"));

    admin.add("alice", goodPassword);
    const auto withAlice = admin.usernames();
    EXPECT_NE(withAlice.end(), std::find(withAlice.begin(), withAlice.end(), "alice"));

    // The name is taken: an add that silently replaced the password would make a typo in a script
    // reset somebody else's account.
    try
    {
        admin.add("alice", "Another-pass-1");
        FAIL() << "a second account of the same name was accepted";
    }
    catch (const Exception& exception)
    {
        EXPECT_NE(string::npos, string(exception.message().c_str()).find("already an account"));
    }

    admin.changePassword("alice", "Alice-pass-2");
    {
        Settings settings;
        settings.loadConfiguration(config, {});
        EXPECT_TRUE(settings.userManager().authenticate("alice", "Alice-pass-2"));
        EXPECT_FALSE(settings.userManager().authenticate("alice", goodPassword));
    }

    admin.remove("alice");
    const auto withoutAlice = admin.usernames();
    EXPECT_EQ(withoutAlice.end(), std::find(withoutAlice.begin(), withoutAlice.end(), "alice"));

    try
    {
        admin.remove("alice");
        FAIL() << "removing an absent account was accepted";
    }
    catch (const Exception& exception)
    {
        EXPECT_NE(string::npos, string(exception.message().c_str()).find("There is no account named"));
    }

    filesystem::remove_all(directory);
}

TEST(XMQ_AccountAdmin, refusesWeakPasswordAndBadName)
{
    const auto directory = testDirectory("refusals");
    const auto config = writeConfiguration(directory);

    AccountAdmin admin(config, {});

    try
    {
        admin.add("weak", "short");
        FAIL() << "a weak password was accepted";
    }
    catch (const Exception& exception)
    {
        const string message(exception.message().c_str());
        EXPECT_NE(string::npos, message.find("'weak'")) << message;
        EXPECT_NE(string::npos, message.find("not acceptable")) << message;
    }

    // A colon cannot be read back out of the password file the tool writes, so it is refused where
    // the name is chosen rather than at the export somebody runs a week later.
    try
    {
        admin.add("with:colon", goodPassword);
        FAIL() << "a name with a colon was accepted";
    }
    catch (const Exception& exception)
    {
        EXPECT_NE(string::npos, string(exception.message().c_str()).find("cannot contain ':'"));
    }

    const auto afterRefusals = admin.usernames();
    EXPECT_EQ(afterRefusals.end(), std::find(afterRefusals.begin(), afterRefusals.end(), "weak"));

    filesystem::remove_all(directory);
}

TEST(XMQ_AccountAdmin, importsMosquittoPasswordFile)
{
    const auto directory = testDirectory("import");
    const auto config = writeConfiguration(directory);
    const auto passwordFile = directory / "mosquitto.passwd";

    // One $7$ verifier that has to be copied as it is, one clear-text line that has to be hashed on
    // the way in, and one line no importer can read.
    Buffer(R"(
# Mosquitto 2.0 password file
bob:$7$1000$h0tqVxBwkB9rKAXukTtffzdbBQtNy1q5FBTDwSW4hucfjpqunBbxW10NVnRk7Cfh0lQndnOv2+k4wJavgz1JNw==$02ujkUXlKkJGFzlQHNjUgXwG3XRB1mr3vs8NX5teGCJGbN4hdgSpHNHuj47j8r5SHXsO7GeHpmkpPNhLraVVcQ==
carol:Carol-pass-1
this line is not a password
)")
        .saveToFile(passwordFile);

    AccountAdmin admin(config, {});
    const auto   result = admin.importPasswordFile(passwordFile);
    EXPECT_EQ(2U, result.m_added);
    EXPECT_EQ(0U, result.m_skipped);
    ASSERT_EQ(1U, result.m_problems.size());
    EXPECT_NE(string::npos, result.m_problems.front().find("line 5")) << result.m_problems.front();

    // The verifier is stored as it arrived, and the clear-text password works: the import hashes
    // it rather than storing something nobody can satisfy.
    {
        Settings settings;
        settings.loadConfiguration(config, {});
        EXPECT_EQ("$7$1000", settings.userManager().findUser("bob").m_password.asString().substr(0, 7));
        EXPECT_TRUE(settings.userManager().authenticate("carol", "Carol-pass-1"));
    }

    // A second import is not a way to reset a password somebody has since changed here.
    const auto again = admin.importPasswordFile(passwordFile);
    EXPECT_EQ(0U, again.m_added);
    EXPECT_EQ(2U, again.m_skipped);

    filesystem::remove_all(directory);
}

TEST(XMQ_AccountAdmin, exportsAndReimports)
{
    const auto directory = testDirectory("export");
    const auto config = writeConfiguration(directory);
    const auto exported = directory / "exported.passwd";

    AccountAdmin admin(config, {});
    admin.add("alice", goodPassword);
    admin.add("bob", "Bob-pass-1");

    const auto result = admin.exportPasswordFile(exported);
    // The two accounts just created plus whatever the installation starts with.
    EXPECT_GE(result.m_written, 2U);

    Buffer contents;
    contents.loadFromFile(exported);
    const String text(contents);
    EXPECT_NE(String::npos, text.find("alice:pbkdf2-sha256$")) << text.c_str();
    EXPECT_NE(String::npos, text.find("bob:pbkdf2-sha256$")) << text.c_str();

    // The file is what the import reads, so moving accounts between two nodes is that pair of
    // commands and nothing else.
    const auto otherDirectory = testDirectory("export-target");
    const auto otherConfig = writeConfiguration(otherDirectory);
    AccountAdmin other(otherConfig, {});
    const auto   imported = other.importPasswordFile(exported);
    EXPECT_EQ(2U, imported.m_added);
    EXPECT_EQ(result.m_written - 2, imported.m_skipped);
    ASSERT_TRUE(imported.m_problems.empty());
    const auto importedNames = other.usernames();
    EXPECT_NE(importedNames.end(), std::find(importedNames.begin(), importedNames.end(), "alice"));

    filesystem::remove_all(directory);
    filesystem::remove_all(otherDirectory);
}

TEST(XMQ_AccountAdmin, reloadAccountsPicksUpAChangeMadeElsewhere)
{
    const auto directory = testDirectory("reload");
    const auto config = writeConfiguration(directory);

    // The broker's view: read once at start, and then only when something tells it to read again.
    Settings settings;
    settings.loadConfiguration(config, {});
    ASSERT_FALSE(settings.userManager().hasUser("dave"));

    {
        AccountAdmin other(config, {});
        other.add("dave", "Dave-pass-1");

        // Until the re-read, the broker answers from what it read at start - which is the whole
        // reason SIGHUP has something to do.
        EXPECT_FALSE(settings.userManager().hasUser("dave"));

        EXPECT_NE(String::npos, settings.reloadAccounts().find("database")) << "reload did not say where it read from";
        EXPECT_TRUE(settings.userManager().authenticate("dave", "Dave-pass-1"));

        other.remove("dave");
        EXPECT_TRUE(settings.userManager().hasUser("dave"));
        settings.reloadAccounts();
        EXPECT_FALSE(settings.userManager().hasUser("dave"));
        EXPECT_FALSE(settings.userManager().authenticate("dave", "Dave-pass-1"));
    }

    filesystem::remove_all(directory);
}
