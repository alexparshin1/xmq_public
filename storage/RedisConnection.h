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

#pragma once

#include "StorageConnection.h"

namespace xmq {

/**
 * @brief A Redis-backed StorageConnection.
 *
 * It owns no connection any more: the Redis connections belong to RedisStorage, and the commands
 * that used to run here (the clean start's node-state clear, the TIME reading) are its methods
 * now. What is left is the interface Storage expects of a connection, so the class keeps its
 * place until the last StorageConnection user is gone.
 */
class RedisConnection
    : public StorageConnection
{
public:
    /**
     * @brief Constructor.
     */
    RedisConnection();

    RedisConnection(const RedisConnection&) = delete;

    RedisConnection(RedisConnection&&) = delete;

    RedisConnection& operator=(const RedisConnection&) = delete;

    RedisConnection& operator=(RedisConnection&&) = delete;

    /**
     * @brief Destructor.
     */
    ~RedisConnection() override = default;

    void connect(bool persistent) override;

    void disconnect() override;

    void initialize(bool reset) override;

    [[nodiscard]] bool persistent() override;

    [[nodiscard]] sptk::DateTime getCurrentTime() const override;
};

} // namespace xmq