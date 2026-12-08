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

#include "ResponseRequest.h"
#include "ResponseRequestCommandLine.h"
#include "base/MessageProperties.h"

#include <atomic>

using namespace std;
using namespace sptk;
using namespace xmq;

ResponseRequest::ResponseRequest(const vector<std::string>& args)
    : Utility(make_shared<ResponseRequestCommandLine>(args))
{
}

int ResponseRequest::run()
{
    if (commandLine().hasOption("help"))
    {
        constexpr int defaultScreenWidth = 80;
        const auto*   colsEnv = getenv("COLS");
        const size_t  screenCols = colsEnv == nullptr ? defaultScreenWidth : string2int(colsEnv);
        commandLine().printHelp(screenCols);
        // The same answer xmq_pub and xmq_sub give: help is not the operation the tool exists for,
        // and a script that mistook it for one should not read success.
        return exitNoReply;
    }

    // Usage errors are reported here, not by the parsing base: the base constructor treats a parse
    // failure as a message and exit, and a required option that was not given keeps its empty
    // default, so neither case can be recognised any earlier than the start of run().
    if (commandLine().getOptionValue("topic").empty())
    {
        CERR("Missing option: -t, --topic is required.");
        return exitUsageError;
    }

    if (commandLine().getOptionValue("response-topic").empty())
    {
        CERR("Missing option: -e, --response-topic is required.");
        return exitUsageError;
    }

    // One request per run. The shared base can open several sessions, and they are what the load
    // tools want, but here each reply would be counted once per session: two clients would call one
    // reply two replies. Said out loud rather than quietly using the first.
    if (runDefinition().m_sessionCount != 1)
    {
        CERR("xmq_rr sends one request per run; -n (sessions) is not supported.");
        return exitUsageError;
    }

    createClients();
    if (connectClients() < clients().size())
    {
        CERR("Not all clients connected.");
        return exitNoReply;
    }

    const auto client = clients().front();

    const auto   requestTopic = commandLine().getOptionValue("topic");
    const auto   responseTopic = commandLine().getOptionValue("response-topic");
    const auto   message = commandLine().getOptionValue("message");
    const auto   correlationData = commandLine().getOptionValue("correlation-data");
    const auto   qos = static_cast<Qos>(commandLine().getOptionValue("qos").toInt());
    const auto   responseCount = max<size_t>(static_cast<size_t>(commandLine().getOptionValue("count").toInt()), 1);
    const auto   waitSeconds = chrono::seconds(commandLine().getOptionValue("wait").toInt());
    const bool   printPayloads = !commandLine().hasOption("quiet");

    // The semaphore is the signal that the count asked for has arrived, so it starts at zero and
    // is posted once - by the reply that completes the count. Posting per reply, or starting it at
    // the count, would end the wait before anything had come: it is a notification, not a tally.
    Semaphore    responsesReceived;
    atomic_size_t repliesSeen {0};

    client->onMessage(
        [printPayloads, responseCount, &responsesReceived, &repliesSeen](const SPublishMessage& publishMessage)
        {
            if (printPayloads)
            {
                // Printed from the receive thread, so the order on stdout is the order the replies
                // arrived in.
                COUT(publishMessage->payload());
            }

            if (++repliesSeen == responseCount)
            {
                responsesReceived.post();
            }
        });

    // Subscribe and wait for the SUBACK before publishing. A fast responder's reply is sent as soon
    // as it sees the request, and a request that arrives before the subscription exists is lost -
    // the tool would then sit through the whole wait for a reply that had already gone by.
    const Destination destination(client::MqttClient::getTopic(responseTopic),
                                  SubscriptionOptions {qos});
    client->subscribe(destination);

    if (!client->waitForSubscribeAck(chrono::seconds(5)))
    {
        CERR("Subscription to \"" << responseTopic << "\" was not acknowledged within 5s.");
        disconnectClients();
        return exitNoReply;
    }

    // The Response Topic property is MQTT 5 only. The protocol version is asked for on the command
    // line, and the base refuses -D properties on anything other than version 5 already; on
    // version 3 the request simply carries no properties and the responder's reply topic is not
    // known to it.
    SMessageProperties properties;
    if (runDefinition().m_protocolVersion == ProtocolVersion::MqttV5)
    {
        properties = make_shared<MessageProperties>();
        properties->setProperty(Property::ResponseTopic, string_view(responseTopic));

        if (!correlationData.empty())
        {
            properties->setProperty(Property::CorrelationData, string_view(correlationData));
        }
    }

    client->publish(client::MqttClient::getTopic(requestTopic), Buffer(message), qos, properties);

    if (qos == Qos::Qos0)
    {
        // QoS 0 has no acknowledgement to wait for, so the only thing keeping the request in the
        // queue until the wait below is the flush.
        client->flush();
    }

    if (!responsesReceived.wait_for(waitSeconds))
    {
        CERR("No responses arrived within " << waitSeconds.count() << "s.");
        disconnectClients();
        return exitNoReply;
    }

    disconnectClients();
    this_thread::sleep_for(100ms);

    return 0;
}
