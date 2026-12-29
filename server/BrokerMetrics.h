/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#pragma once

#include "base/xmq.h"

#include <cstdint>

namespace xmq {

/**
 * @brief A copy of the broker counters a scrape reports.
 *
 * Copied rather than read through a pointer to the server: the exporter answers on its own
 * thread, and stopping the broker destroys the object the pointer would name. The controller
 * fills this while it holds the lock that guards that object.
 */
struct BrokerMetrics
{
    uint64_t clientsConnected {0};
    uint64_t clientsDisconnected {0};
    uint64_t clientsMaximum {0};
    uint64_t clientsTotal {0};

    uint64_t messagesReceived {0};
    uint64_t messagesSent {0};
    uint64_t publishReceived {0};
    uint64_t publishSent {0};
    uint64_t publishDropped {0};
    uint64_t publishDuplicate {0};
    uint64_t publishRateLimited {0};
    uint64_t sparkplugInvalidPayloads {0};

    uint64_t messagesRetained {0};
    uint64_t messagesStored {0};
    uint64_t bytesReceived {0};
    uint64_t bytesSent {0};
    uint64_t subscriptions {0};
    uint64_t clusterMessagesReceived {0};

    uint64_t queueReceive {0};
    uint64_t queueSend {0};
    uint64_t queueDelivery {0};
    uint64_t writeCapacityPauses {0};
    uint64_t writeCapacityPausedSessions {0};

    uint64_t clusterEnabled {0};
    uint64_t clusterNodes {0};
    uint64_t clusterConnectedPeers {0};
    uint64_t clusterLinks {0};
    uint64_t clusterReady {0};

    uint64_t uptimeSeconds {0};
};

} // namespace xmq