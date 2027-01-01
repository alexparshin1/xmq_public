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

/**
 * @file ChallengeResponse.cpp
 * @brief A test-only enhanced authenticator that runs one AUTH exchange.
 *
 * Not a sample, and not to be copied. It answers the first step with a fixed challenge and only
 * admits the client that sends the matching answer back - which is all the broker's AUTH-exchange
 * path needs in order to be driven by a test.
 */

#include "extension/XmqExtension.h"

#include <cstring>
#include <string>

namespace {

class ChallengeResponse : public xmq::XmqExtensionBase
{
public:
    using XmqExtensionBase::XmqExtensionBase;

    xmq_enhanced_decision authenticateStep(const xmq_enhanced_request& request,
                                           char* challenge, size_t challengeSize,
                                           size_t* challengeLength) override
    {
        if (xmq::view(request.method) != "test")
        {
            return XMQ_ENHANCED_NOT_HANDLED;
        }
        const std::string_view data(xmq::view(request.method_data));
        if (data.empty())
        {
            const char* text = "test-challenge";
            const auto  textLength = std::strlen(text);
            if (challengeSize < textLength)
            {
                *challengeLength = 0;
                return XMQ_ENHANCED_SUBSYSTEM_ERROR;
            }
            std::memcpy(challenge, text, textLength);
            *challengeLength = textLength;
            return XMQ_ENHANCED_CONTINUE;
        }
        return data == "correct-answer" ? XMQ_ENHANCED_ALLOW : XMQ_ENHANCED_DENY;
    }
};

} // namespace

XMQ_DEFINE_EXTENSION(ChallengeResponse, "challenge-response", "1.0", XMQ_CAP_ENHANCED_AUTHENTICATOR, "authentication")
