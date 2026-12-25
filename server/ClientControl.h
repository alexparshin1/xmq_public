/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace xmq {

/**
 * @brief Administrative action on one client session.
 */
enum class ClientAction : uint8_t
{
    Disconnect,        ///< Close the connected client.
    DeleteSession,     ///< Remove the session, its queued messages and its stored record.
    ListSubscriptions, ///< Report the session's subscriptions.
    Subscribe,         ///< Add or replace a subscription for the session.
    Unsubscribe        ///< Remove one of the session's subscriptions.
};

/**
 * @brief One subscription shown by the client administration API.
 */
struct ClientSubscriptionDescription
{
    std::string topic;
    int         qos {0};
    int         options {0};
};

/**
 * @brief Request for an administrative client action.
 *
 * The same value is passed locally and across a cluster link request, so it carries every field
 * the action needs and no pointer into a session.
 */
struct ClientControlRequest
{
    ClientAction action {ClientAction::ListSubscriptions};
    std::string  clientId;
    bool         publishWill {false}; ///< Disconnect: publish the client's last will.
    std::string  topic;              ///< Subscribe and unsubscribe.
    int          qos {0};            ///< Subscribe: maximum QoS, 0..2.
};

/**
 * @brief Outcome of an administrative client action.
 */
struct ClientControlResult
{
    bool                                     success {false};
    std::string                              error;
    std::vector<ClientSubscriptionDescription> subscriptions;
};

} // namespace xmq
