/*
╔══════════════════════════════════════════════════════════════════════════════╗
║                       XMQ Message QUEUE                                      ║
╟──────────────────────────────────────────────────────────────────────────────╢
║  copyright            © 1999-2026 by Alexey Parshin                          ║
║  email                alexeyp@gmail.com                                      ║
╚══════════════════════════════════════════════════════════════════════════════╝
*/

#include "StorageBackend.h"
#include "RedisStorage.h"
#include "SQLStorage.h"
#include "common/RedisCredentials.h"

#include <algorithm>
#include <cctype>

using namespace std;
using namespace sptk;
using namespace xmq;

namespace {

string schemeOf(const string_view uri)
{
    string scheme = string(uri.substr(0, uri.find("://")));
    transform(scheme.begin(), scheme.end(), scheme.begin(), [](const unsigned char c)
    {
        return static_cast<char>(tolower(c));
    });
    return scheme;
}

} // namespace

SStorageBackend xmq::createStorageBackend(string uri, Server* server, const size_t connectionPoolSize,
                                          const bool cleanStart)
{
    const auto poolSize = max<size_t>(connectionPoolSize, 1);
    const auto scheme = schemeOf(uri);
    if (scheme == "redis" || scheme == "rediss")
    {
        URL connectString = redisConfiguredUrl(uri);
        if (const auto [hostname, port] = connectString.hostAndPort(); hostname.empty())
        {
            connectString = URL("redis", "localhost", 6379, connectString.username(), connectString.password());
        }
        return make_shared<RedisStorage>(connectString, server, poolSize, cleanStart);
    }
    if (SQLStorage::dialectOf(uri))
    {
        return make_shared<SQLStorage>(move(uri), server, poolSize, cleanStart);
    }
    throw Exception(format("Storage URI scheme '{}' is not supported; use redis://, sqlite3://, postgresql:// or mysql://.",
                           scheme.empty() ? string("<empty>") : scheme));
}
