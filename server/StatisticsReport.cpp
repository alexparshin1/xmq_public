/*
╔══════════════════════════════════════════════════════════════════════════════╗
║                       XMQ Message QUEUE                                      ║
╟══════════════════════════════════════════════════════════════════════════════╢
║  copyright            © 1999-2026 by Alexey Parshin                          ║
║  email                alexeyp@gmail.com                                      ║
║  code review                                                                 ║
╟══════════════════════════════════════════════════════════════════════════════╢
║  This Source Code Form is subject to the terms of the Mozilla Public         ║
║  License, v. 2.0. If a copy of the MPL was not distributed with this         ║
║  file, You can obtain one at https://mozilla.org/MPL/2.0/.                   ║
╚══════════════════════════════════════════════════════════════════════════════╝
*/

#include "StatisticsReport.h"
#include "PrometheusExporter.h"

#include <string>

using namespace std;

namespace xmq {

vector<string> statisticsReport(const BrokerMetrics& metrics)
{
    vector<string> lines;
    lines.reserve(8);

    lines.push_back("Statistics: clients " + to_string(metrics.clientsConnected) + " connected, " +
                    to_string(metrics.clientsDisconnected) + " disconnected, " +
                    to_string(metrics.clientsTotal) + " total, peak " +
                    to_string(metrics.clientsMaximum) + ".");

    lines.push_back("Statistics: messages " + to_string(metrics.messagesReceived) + " received, " +
                    to_string(metrics.messagesSent) + " sent; publishes " +
                    to_string(metrics.publishReceived) + " received, " + to_string(metrics.publishSent) +
                    " sent, " + to_string(metrics.publishDropped) + " dropped, " +
                    to_string(metrics.publishDuplicate) + " duplicate, " +
                    to_string(metrics.publishRateLimited) + " rate-limited, " +
                    to_string(metrics.sparkplugInvalidPayloads) + " SparkplugB invalid.");

    lines.push_back("Statistics: retained " + to_string(metrics.messagesRetained) + ", stored " +
                    to_string(metrics.messagesStored) + ", subscriptions " + to_string(metrics.subscriptions) + ".");

    lines.push_back("Statistics: traffic " + to_string(metrics.bytesReceived) + " bytes received, " +
                    to_string(metrics.bytesSent) + " bytes sent.");

    lines.push_back("Statistics: queues " + to_string(metrics.queueReceive) + " receive, " +
                    to_string(metrics.queueSend) + " send, " + to_string(metrics.queueDelivery) + " delivery.");

    // The pause counters are only worth a line once there has been a pause: printed every time,
    // a row of zeroes teaches the reader to skip the line that matters.
    if (metrics.writeCapacityPauses > 0 || metrics.writeCapacityPausedSessions > 0)
    {
        lines.push_back("Statistics: delivery pauses " + to_string(metrics.writeCapacityPauses) +
                        ", sessions paused now " + to_string(metrics.writeCapacityPausedSessions) + ".");
    }

    // Cluster figures on a node with no cluster are four zeroes that describe nothing.
    if (metrics.clusterEnabled != 0)
    {
        lines.push_back("Statistics: cluster nodes " + to_string(metrics.clusterNodes) +
                        ", peers connected " + to_string(metrics.clusterConnectedPeers) +
                        ", links " + to_string(metrics.clusterLinks) +
                        ", messages from peers " + to_string(metrics.clusterMessagesReceived) + ".");
    }

    lines.push_back("Statistics: uptime " + to_string(metrics.uptimeSeconds) + " seconds.");

    return lines;
}

} // namespace xmq
