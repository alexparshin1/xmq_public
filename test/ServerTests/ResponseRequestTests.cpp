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

#include "test/ServerTests_Suite.h"
#include "test/ServerTests/ServerTests.h"
#include "test/SubscribeAndWait.h"

#include "client/MqttClient.h"
#include "utilities/ResponseRequest.h"

#include <atomic>

using namespace std;
using namespace sptk;
using namespace std::chrono_literals;

namespace xmq {

namespace {

/// The responder every request/response exchange needs: it listens on the request topic and answers
/// on the response topic the request names, the way an MQTT 5 service does.
class Responder
{
public:
    Responder(const string& clientId, const string& requestTopic)
        : m_client(make_shared<client::MqttClient>(ServerTests_Suite::logEngine()))
    {
        const ConnectCredentials credentials {clientId, "user", "secret"};
        if (m_client->connect(Host("localhost", ServerTests_Suite::TestTcpPortNumber), credentials,
                              {.m_cleanSession = true}) != ReasonCode::Success)
        {
            throw Exception("the responder could not connect");
        }

        m_client->onMessage([this](const SPublishMessage& request)
                            {
                                if (++m_requests == 0)
                                {
                                    return;
                                }

                                // The response topic and the correlation data travel with the
                                // request; both are MQTT 5 properties. An empty response topic
                                // means the request did not ask for a reply at all.
                                const auto properties = request->getProperties();
                                if (!properties)
                                {
                                    return;
                                }

                                string_view responseTopic;
                                if (!properties->getProperty(Property::ResponseTopic, responseTopic) ||
                                    responseTopic.empty())
                                {
                                    return;
                                }

                                auto reply = make_shared<MessageProperties>();
                                string_view correlationData;
                                if (properties->getProperty(Property::CorrelationData, correlationData))
                                {
                                    reply->setProperty(Property::CorrelationData, correlationData);
                                }
                                reply->setProperty(Property::ResponseTopic, responseTopic);

                                m_client->publish(client::MqttClient::getTopic(string(responseTopic)),
                                                  Buffer(m_replyPayload), Qos::Qos0, reply);
                                m_client->flush();
                            });

        if (!test::subscribeAndWait(m_client, Destination(client::MqttClient::getTopic(requestTopic))))
        {
            throw Exception("the responder could not subscribe");
        }
    }

    ~Responder() { m_client->disconnect(); }

    [[nodiscard]] int requests() const { return m_requests.load(); }

private:
    shared_ptr<client::MqttClient> m_client;
    atomic_int                     m_requests {0};
    string                         m_replyPayload {"the answer"};
};

} // namespace

/**
 * @brief xmq_rr against a live broker, end to end.
 *
 * The tool's logic lives in the xmq_utils library precisely so this can be done here: a real server,
 * a real responder, and the tool's own run() - no reimplementation of the exchange in the test,
 * which would test the test.
 */
class ResponseRequestTests : public ServerTests_Suite
{
protected:
    static vector<string> toolArguments(const vector<string>& extra)
    {
        vector<string> args {"xmq_rr",
                             "-h", "localhost",
                             "-p", to_string(TestTcpPortNumber),
                             "-u", "user",
                             "-P", "secret",
                             "-V", "5"};
        args.insert(args.end(), extra.begin(), extra.end());
        return args;
    }
};

TEST_F(ResponseRequestTests, AReplyIsPrintedAndExitsZero)
{
    Responder responder("rr-responder-1", "rr/request/1");

    ResponseRequest tool(toolArguments({"-t", "rr/request/1", "-e", "rr/response/1", "-m", "ping", "-w", "5"}));
    EXPECT_EQ(0, tool.run());
    EXPECT_EQ(1, responder.requests());
}

TEST_F(ResponseRequestTests, NoResponderExitsNonZeroWithinTheWait)
{
    // Nothing answers on this topic. The tool must wait out its timeout and report failure: an exit
    // of zero here would tell a script it had an answer it never had.
    const auto started = chrono::steady_clock::now();
    ResponseRequest tool(toolArguments({"-t", "rr/request/nobody", "-e", "rr/response/nobody", "-w", "2"}));
    EXPECT_NE(0, tool.run());
    EXPECT_LT(chrono::steady_clock::now() - started, 10s);
}

TEST_F(ResponseRequestTests, TheCountIsHowManyRepliesEndTheWait)
{
    // Two replies asked for and one sent: the tool must keep waiting and then fail, rather than take
    // the first reply for the number it asked for. That is the difference between a semaphore used
    // as a signal and one used as a tally.
    Responder responder("rr-responder-2", "rr/request/2");

    ResponseRequest tool(toolArguments({"-t", "rr/request/2", "-e", "rr/response/2", "-c", "2", "-w", "3"}));
    EXPECT_NE(0, tool.run()) << "one reply must not satisfy a request for two";
}

} // namespace xmq
