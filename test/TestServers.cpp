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

#include "TestServers.h"
#include "storage/StorageBackend.h"

#include <cstdlib>

#include "common/DirectoryNames.h"

using namespace std;
using namespace sptk;

namespace xmq {

shared_ptr<Host> TestServers::getServerHost(const uint16_t port, const std::string& hostname)
{
    // Function-local statics, not namespace/class statics: getServerHost is reached during static
    // initialization - a file-scope global in Session_ContinueAfterRestart.cpp calls
    // dbConnectString() - and the initialization order of statics across translation units is
    // unspecified. Constructing these on first use guarantees they exist before they are read,
    // instead of operating on an as-yet-unconstructed map and access-violating at process start.
    static const string                    defaultServer("127.0.0.1");
    static map<uint16_t, shared_ptr<Host>> hosts;

    if (const auto& iterator = hosts.find(port);
        iterator != hosts.end())
    {
        return iterator->second;
    }

    const auto host = localhostHasListener(port)
                          ? make_shared<Host>(hostname, port)
                          : make_shared<Host>(defaultServer, port);
    return host;
}

bool TestServers::localhostHasListener(const uint16_t port)
{
    try
    {
        TCPSocket socket;
        socket.open(Host("localhost", port));
        socket.close();
    }
    catch (const Exception&)
    {
        return false;
    }
    return true;
}

String TestServers::dbConnectString(const StorageType type)
{
    String connectString;
    switch (type)
    {
        case StorageType::SQLite3:
            connectString = DirectoryNames::sqliteUri(DirectoryNames::tempDirectory() / "xmq_test.db");
            break;
        case StorageType::Dummy:
            break;
    }
    return connectString;
} // namespace xmq

string TestServers::databaseName()
{
    const char* configured = std::getenv("XMQ_TEST_DATABASE");
    return configured != nullptr && *configured != '\0' ? configured : "xmq_test";
}

String TestServers::sharedDatabaseUri(const string& host, const string& scheme)
{
    return String(scheme + "://gtest:test#123@" + host + "/" + databaseName());
}

String TestServers::redisUri()
{
    if (const auto* fromEnvironment = ::getenv("XMQ_TEST_REDIS");
        fromEnvironment != nullptr && *fromEnvironment != 0)
    {
        return fromEnvironment;
    }
    // Database 2: the developers' runs. The build farm uses database 1 (it sets XMQ_TEST_REDIS),
    // because every test ends with FLUSHDB - and when both used database 0 on one server, each wiped
    // the other's sessions in the middle of a test.
    return "redis://redis_server:6379/2";
}

String TestServers::storageUri()
{
    for (const char* name: {"XMQ_TEST_STORAGE", "XMQ_TEST_PERSISTENCE_URI"})
    {
        if (const auto* fromEnvironment = ::getenv(name); fromEnvironment != nullptr && *fromEnvironment != 0)
        {
            return fromEnvironment;
        }
    }
    return redisUri();
}

void TestServers::resetStorage() noexcept
{
    try
    {
        const string uri = storageUri().c_str();
        const auto   backend = createStorageBackend(uri, nullptr, 1, false);
        if (uri.starts_with("redis://") || uri.starts_with("rediss://"))
        {
            // RedisStorage::connect validates the stored identity, and invalidStoredIdentityIsRefused
            // deliberately leaves an invalid value. Clear the database without connecting first so
            // this reset cannot throw and leave the invalid value for every later Redis test.
            backend->clearAll();
            backend->disconnect();
            return;
        }
        backend->connect();
        backend->clearAll();
        backend->disconnect();
    }
    catch (const Exception&)
    {
        // Nothing to clean if there is nothing to connect to.
    }
}

} // namespace xmq
