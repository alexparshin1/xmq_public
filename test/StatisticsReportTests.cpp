/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "server/PrometheusExporter.h"
#include "server/StatisticsReport.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <string>
#include <vector>

using namespace std;
using namespace xmq;

namespace {

bool contains(const vector<string>& lines, const string& text)
{
    return any_of(lines.begin(), lines.end(),
                  [&](const string& line) { return line.find(text) != string::npos; });
}

/// A broker that has seen traffic, a cluster member, and one delivery pause - so every line the
/// report can write is written.
BrokerMetrics busyBroker()
{
    BrokerMetrics metrics;
    metrics.clientsConnected = 3;
    metrics.clientsDisconnected = 340;
    metrics.clientsMaximum = 7;
    metrics.clientsTotal = 343;
    metrics.messagesReceived = 1200;
    metrics.messagesSent = 1180;
    metrics.publishReceived = 1100;
    metrics.publishSent = 1080;
    metrics.publishDropped = 2;
    metrics.publishDuplicate = 3;
    metrics.publishRateLimited = 1;
    metrics.messagesRetained = 12;
    metrics.messagesStored = 4;
    metrics.bytesReceived = 500000;
    metrics.bytesSent = 480000;
    metrics.subscriptions = 9;
    metrics.clusterMessagesReceived = 77;
    metrics.queueReceive = 1;
    metrics.queueSend = 2;
    metrics.queueDelivery = 3;
    metrics.writeCapacityPauses = 4;
    metrics.writeCapacityPausedSessions = 1;
    metrics.clusterEnabled = 1;
    metrics.clusterNodes = 2;
    metrics.clusterConnectedPeers = 1;
    metrics.clusterLinks = 1;
    metrics.uptimeSeconds = 3600;
    return metrics;
}

} // namespace

TEST(XMQ_StatisticsReport, writesEverySubjectOnItsOwnLine)
{
    const auto lines = statisticsReport(busyBroker());

    ASSERT_EQ(8u, lines.size());
    for (const auto& line: lines)
    {
        EXPECT_EQ(0u, line.rfind("Statistics: ", 0)) << line;
        EXPECT_NE(string::npos, line.find_first_of("0123456789")) << line;
    }

    EXPECT_EQ("Statistics: clients 3 connected, 340 disconnected, 343 total, peak 7.", lines[0]);
    EXPECT_EQ("Statistics: messages 1200 received, 1180 sent; publishes 1100 received, 1080 sent, 2 dropped, "
              "3 duplicate, 1 rate-limited, 0 SparkplugB invalid.",
              lines[1]);
    EXPECT_EQ("Statistics: retained 12, stored 4, subscriptions 9.", lines[2]);
    EXPECT_EQ("Statistics: traffic 500000 bytes received, 480000 bytes sent.", lines[3]);
    EXPECT_EQ("Statistics: queues 1 receive, 2 send, 3 delivery.", lines[4]);
    EXPECT_EQ("Statistics: delivery pauses 4, sessions paused now 1.", lines[5]);
    EXPECT_EQ("Statistics: cluster nodes 2, peers connected 1, links 1, messages from peers 77.", lines[6]);
    EXPECT_EQ("Statistics: uptime 3600 seconds.", lines[7]);
}

/// A broker with no cluster and no pause has nothing to say about either; a row of zeroes would
/// teach the reader to skip the line that matters.
TEST(XMQ_StatisticsReport, leavesOutWhatNeverHappened)
{
    BrokerMetrics idle;
    idle.clientsConnected = 1;
    idle.clientsTotal = 1;

    const auto lines = statisticsReport(idle);

    ASSERT_EQ(6u, lines.size());
    EXPECT_FALSE(contains(lines, "delivery pauses"));
    EXPECT_FALSE(contains(lines, "cluster"));
    EXPECT_TRUE(contains(lines, "uptime 0 seconds."));
}

/// The counters a stopped broker would report are zeroes; the report is only asked for a running
/// one, and one connection with no traffic has to read as exactly that rather than as an idle
/// cluster.
TEST(XMQ_StatisticsReport, aQuietBrokerSaysItHasOneClient)
{
    BrokerMetrics quiet;
    quiet.clientsConnected = 1;
    quiet.clientsTotal = 1;

    const auto lines = statisticsReport(quiet);

    EXPECT_EQ("Statistics: clients 1 connected, 0 disconnected, 1 total, peak 0.", lines[0]);
    EXPECT_EQ("Statistics: messages 0 received, 0 sent; publishes 0 received, 0 sent, 0 dropped, "
              "0 duplicate, 0 rate-limited, 0 SparkplugB invalid.", lines[1]);
}
