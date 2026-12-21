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

#include "RedisConnection.h"

#include <sptk5/net/URL.h>

using namespace std;
using namespace sptk;
using namespace xmq;

RedisConnection::RedisConnection()
{
}

void RedisConnection::connect(const bool persistent)
{
    // Nothing to open: the connections belong to RedisStorage, and Storage::initialize()
    // only records whether this node is persistent.
    (void) persistent;
}

void RedisConnection::disconnect()
{
}

void RedisConnection::initialize(const bool reset)
{
    // A clean start is scoped to the owning node and runs on RedisStorage's connections, so
    // there is deliberately nothing to do here.
    (void) reset;
}

bool RedisConnection::persistent()
{
    return true;
}

DateTime RedisConnection::getCurrentTime() const
{
    // Host time: the backend's clock is RedisStorage::now(), and this shell has no connection to
    // read it from. It exists only to keep the StorageConnection interface whole.
    return DateTime::Now();
}