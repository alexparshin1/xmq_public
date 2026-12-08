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

#include "base/xmq-config.h"
#include "ResponseRequestCommandLine.h"

using namespace std;
using namespace sptk;

namespace xmq {

ResponseRequestCommandLine::ResponseRequestCommandLine(const std::vector<std::string>& args)
    : UtilityCommandLine("xmq_rr " + sptk::String(XMQ_VERSION_NUMBER),
                         "MQTT version 5/3.1.1/3.1 request/response client",
                         "xmq_rr [options]")
{
    const Visibility alwaysVisible("");
    defineParameter("topic", "t", "topic", "", alwaysVisible, "",
                    "Request topic to publish the request to.");
    defineParameter("response-topic", "e", "topic", "", alwaysVisible, "",
                    "Response topic to subscribe to for the reply.");
    defineParameter("message", "m", "text", "", alwaysVisible, "",
                    "Request payload. The default is an empty payload.");
    defineParameter("qos", "q", "QOS", R"(^(0|1|2)$)", alwaysVisible, "0",
                    "Message QOS: {0,1,2}.");
    defineParameter("count", "c", "number", R"(^\d+$)", alwaysVisible, "1",
                    "How many responses to wait for.");
    defineParameter("wait", "w", "seconds", R"(^\d+$)", alwaysVisible, "10",
                    "Seconds to wait for the responses before giving up.");
    defineParameter("correlation-data", "C", "data", "", alwaysVisible, "",
                    "Correlation data for the request. Not sent when empty.");
    defineOption("quiet", "", alwaysVisible,
                 "Don't print the response payloads to stdout, only use the exit code.");
    defineOption("debug", "d", alwaysVisible, "Print debug messages.");
    defineOption("help", "", alwaysVisible, "Print this help.");

    addNote("Request/response",
            "The request is published with the Response Topic property pointing at the response "
            "topic, so an MQTT 5 responder sends its replies back there. The properties need "
            "--protocol-version 5; on MQTT 3 the request goes out without them.\n"
            "The tool exits with 0 when at least one response arrived, 1 on a connection error or "
            "when no response arrived within --wait seconds, and 2 when --topic or "
            "--response-topic is missing. It sends one request per run, so -n (sessions) is "
            "refused rather than quietly sending one.");

    initCommandLine(args);
}

} // namespace xmq