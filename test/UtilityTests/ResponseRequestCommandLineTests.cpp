/*
╔══════════════════════════════════════════════════════════════════════════════╗
║                       XMQ Message QUEUE                                      ║
╟──────────────────────────────────────────────────────────────────────────────╢
║  copyright            © 1999-2026 by Alexey Parshin                          ║
║  email                alexeyp@gmail.com                                      ║
║  This Source Code Form is subject to the terms of the Mozilla Public         ║
║  License, v. 2.0. If a copy of the MPL was not distributed with this         ║
║  file, You can obtain one at https://mozilla.org/MPL/2.0/.                   ║
╚══════════════════════════════════════════════════════════════════════════════╝
*/

#include "utilities/ResponseRequestCommandLine.h"
#include <gtest/gtest.h>

using namespace std;
using namespace xmq;

/**
 * The defaults of the options this tool adds to the shared base: qos 0, one response, ten seconds.
 * No option may be given on the command line here, so every value comes from defineParameter()'s
 * default.
 */
TEST(ResponseRequestCommandLineTests, Defaults)
{
    const ResponseRequestCommandLine commandLine({"xmq_rr", "-t", "req", "-e", "resp"});

    EXPECT_TRUE(commandLine.getError().empty());
    EXPECT_EQ(commandLine.getOptionValue("qos"), "0");
    EXPECT_EQ(commandLine.getOptionValue("count"), "1");
    EXPECT_EQ(commandLine.getOptionValue("wait"), "10");
    EXPECT_EQ(commandLine.getOptionValue("message"), "");
    EXPECT_EQ(commandLine.getOptionValue("correlation-data"), "");
    EXPECT_FALSE(commandLine.hasOption("quiet"));
}

/**
 * Every option of the tool, at once. The four it defines itself are checked against their values;
 * the base options only against that they were recognised, because their defaults are not what
 * this test is about.
 */
TEST(ResponseRequestCommandLineTests, AllOptionsAreParsed)
{
    const ResponseRequestCommandLine commandLine({"xmq_rr",
                                                  "-t", "request/topic",
                                                  "-e", "response/topic",
                                                  "-m", "hello",
                                                  "-q", "2",
                                                  "-c", "3",
                                                  "-w", "20",
                                                  "-C", "corr",
                                                  "--quiet",
                                                  "-h", "10.0.0.5",
                                                  "-p", "1884",
                                                  "-u", "bob",
                                                  "-P", "secret",
                                                  "-i", "rr-client",
                                                  "-V", "5"});

    EXPECT_TRUE(commandLine.getError().empty());
    EXPECT_EQ(commandLine.getOptionValue("topic"), "request/topic");
    EXPECT_EQ(commandLine.getOptionValue("response-topic"), "response/topic");
    EXPECT_EQ(commandLine.getOptionValue("message"), "hello");
    EXPECT_EQ(commandLine.getOptionValue("qos"), "2");
    EXPECT_EQ(commandLine.getOptionValue("count"), "3");
    EXPECT_EQ(commandLine.getOptionValue("wait"), "20");
    EXPECT_EQ(commandLine.getOptionValue("correlation-data"), "corr");
    EXPECT_TRUE(commandLine.hasOption("quiet"));
    EXPECT_TRUE(commandLine.hasOption("host"));
    EXPECT_TRUE(commandLine.hasOption("port"));
    EXPECT_TRUE(commandLine.hasOption("username"));
    EXPECT_TRUE(commandLine.hasOption("password"));
    EXPECT_TRUE(commandLine.hasOption("client-id"));
    EXPECT_TRUE(commandLine.hasOption("protocol-version"));
}

/**
 * The tool's own exit code 2 exists for a required option that was not given, and the parsing base
 * keeps such an option at its empty default rather than reporting it. The test checks what the
 * parsed command line itself shows: the option is absent from the values, so run() can see it.
 */
TEST(ResponseRequestCommandLineTests, MissingRequiredTopicIsAnEmptyValue)
{
    const ResponseRequestCommandLine commandLine({"xmq_rr", "-e", "resp"});

    EXPECT_TRUE(commandLine.getError().empty());
    EXPECT_FALSE(commandLine.hasOption("topic"));
    EXPECT_EQ(commandLine.getOptionValue("topic"), "");
}

TEST(ResponseRequestCommandLineTests, MissingRequiredResponseTopicIsAnEmptyValue)
{
    const ResponseRequestCommandLine commandLine({"xmq_rr", "-t", "req"});

    EXPECT_TRUE(commandLine.getError().empty());
    EXPECT_FALSE(commandLine.hasOption("response-topic"));
    EXPECT_EQ(commandLine.getOptionValue("response-topic"), "");
}

/**
 * -t and -e are required, so neither may be mistaken for the other: both carry a topic value and
 * the tool has to keep them apart.
 */
TEST(ResponseRequestCommandLineTests, TopicAndResponseTopicAreDistinct)
{
    const ResponseRequestCommandLine commandLine({"xmq_rr", "-t", "req", "-e", "resp"});

    EXPECT_TRUE(commandLine.getError().empty());
    EXPECT_TRUE(commandLine.hasOption("topic"));
    EXPECT_TRUE(commandLine.hasOption("response-topic"));
    EXPECT_NE(commandLine.getOptionValue("topic"), commandLine.getOptionValue("response-topic"));
}

/**
 * The short options of this tool collide with none of the base's or xmq_pub's: -c is the response
 * count, not xmq_pub's "disable clean session", and -C is correlation data, where -c would have
 * been the obvious letter for a count.
 */
TEST(ResponseRequestCommandLineTests, ShortOptionsDoNotCollideWithTheBase)
{
    const ResponseRequestCommandLine commandLine({"xmq_rr", "-t", "req", "-e", "resp", "-c", "5", "-C", "corr"});

    EXPECT_TRUE(commandLine.getError().empty());
    EXPECT_EQ(commandLine.getOptionValue("count"), "5");
    EXPECT_EQ(commandLine.getOptionValue("correlation-data"), "corr");
    EXPECT_FALSE(commandLine.hasOption("disable-clean-session"));
}

/**
 * An invalid value for an option with a validation pattern is refused by the parser, the same way
 * the base options are.
 */
TEST(ResponseRequestCommandLineTests, InvalidValuesAreRejected)
{
    const ResponseRequestCommandLine badQos({"xmq_rr", "-t", "req", "-e", "resp", "-q", "5"});
    EXPECT_FALSE(badQos.getError().empty());

    const ResponseRequestCommandLine badCount({"xmq_rr", "-t", "req", "-e", "resp", "-c", "many"});
    EXPECT_FALSE(badCount.getError().empty());

    const ResponseRequestCommandLine badWait({"xmq_rr", "-t", "req", "-e", "resp", "-w", "ten"});
    EXPECT_FALSE(badWait.getError().empty());
}