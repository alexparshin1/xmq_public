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

#pragma once

#include "Utility.h"
#include <sptk5/cutils>

namespace xmq {

/**
 * @brief Request/response utility: publishes one request and waits for the replies.
 *
 * The request carries the Response Topic property (and optionally Correlation Data), so an MQTT 5
 * responder sends its replies to the response topic, which the utility subscribes to first and
 * prints to stdout as they arrive.
 */
class ResponseRequest final : public Utility
{
public:
    /**
     * @brief Constructor.
     * @param args              Command line arguments.
     */
    explicit ResponseRequest(const std::vector<std::string>& args);

    /**
     * @brief Run the application (publish the request, wait for the responses).
     * @return Exit code.
     */
    int run() override;

private:
    /// A required option was not given.
    static constexpr int exitUsageError = 2;

    /// No response arrived within the wait.
    static constexpr int exitNoReply = 1;
};

} // namespace xmq