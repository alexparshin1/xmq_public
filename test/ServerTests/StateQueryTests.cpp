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

#include "server/StateQuery.h"

#include <gtest/gtest.h>

#include <string>

using namespace std;
using namespace xmq;

namespace {

string refusal(const string& query)
{
    try
    {
        (void) StateQuery::parse(query);
    }
    catch (const invalid_argument& exception)
    {
        return exception.what();
    }
    return {};
}

StateQuery parse(const string& query)
{
    return StateQuery::parse(query);
}

} // namespace

TEST(XMQ_StateQuery, parsesEachTarget)
{
    EXPECT_EQ(parse("SELECT COUNT(clients)").target(), StateTarget::Clients);
    EXPECT_EQ(parse("select count(subscriptions)").target(), StateTarget::Subscriptions);
    EXPECT_EQ(parse("  SELECT\n COUNT ( topics ) ;  ").target(), StateTarget::Topics);
    EXPECT_TRUE(parse("SELECT COUNT(clients)").conditions().empty());
}

TEST(XMQ_StateQuery, parsesConditionsInTheOrderWritten)
{
    const auto query = parse("SELECT COUNT(clients) WHERE client_id LIKE 'sensor-%' AND connected = true "
                             "AND clean_session = false AND queue_depth >= 5 AND listener = 'tcp:1883'");
    ASSERT_EQ(query.conditions().size(), 5U);

    EXPECT_EQ(query.conditions()[0].m_field, StateQuery::Field::ClientId);
    EXPECT_EQ(query.conditions()[0].m_operator, StateQuery::Operator::Like);
    EXPECT_EQ(query.conditions()[0].m_text, "sensor-%");

    EXPECT_EQ(query.conditions()[1].m_field, StateQuery::Field::Connected);
    EXPECT_TRUE(query.conditions()[1].m_boolean);

    EXPECT_EQ(query.conditions()[2].m_field, StateQuery::Field::CleanSession);
    EXPECT_FALSE(query.conditions()[2].m_boolean);

    EXPECT_EQ(query.conditions()[3].m_field, StateQuery::Field::QueueDepth);
    EXPECT_EQ(query.conditions()[3].m_operator, StateQuery::Operator::GreaterOrEqual);
    EXPECT_EQ(query.conditions()[3].m_number, 5);

    EXPECT_EQ(query.conditions()[4].m_field, StateQuery::Field::Listener);
    EXPECT_EQ(query.conditions()[4].m_text, "tcp:1883");
}

TEST(XMQ_StateQuery, parsesSubscriptionAndTopicConditions)
{
    const auto subscriptions = parse("SELECT COUNT(subscriptions) WHERE filter = 'sensors/#' AND client_id = 'a'");
    ASSERT_EQ(subscriptions.conditions().size(), 2U);
    EXPECT_EQ(subscriptions.conditions()[0].m_field, StateQuery::Field::Filter);
    EXPECT_EQ(subscriptions.conditions()[0].m_text, "sensors/#");

    const auto topics = parse("SELECT COUNT(topics) WHERE topic = 'sites/+'");
    ASSERT_EQ(topics.conditions().size(), 1U);
    EXPECT_EQ(topics.conditions()[0].m_field, StateQuery::Field::Topic);
    EXPECT_EQ(topics.conditions()[0].m_text, "sites/+");
}

TEST(XMQ_StateQuery, aQuotedValueCarriesADoubledQuote)
{
    const auto query = parse("SELECT COUNT(clients) WHERE client_id = 'it''s here'");
    ASSERT_EQ(query.conditions().size(), 1U);
    EXPECT_EQ(query.conditions()[0].m_text, "it's here");
}

TEST(XMQ_StateQuery, refusesAnythingThatIsNotACount)
{
    // A write is refused by name: the message has to say what it would have done, not merely that
    // the query failed to parse.
    EXPECT_NE(refusal("DELETE FROM clients").find("read-only"), string::npos);
    EXPECT_NE(refusal("UPDATE clients SET x = 1").find("would change the broker's state"), string::npos);
    EXPECT_NE(refusal("SELECT * FROM clients").find("only a count can be read"), string::npos);
    EXPECT_NE(refusal("SELECT client_id FROM clients").find("only a count can be read"), string::npos);
    EXPECT_NE(refusal("SHOW clients").find("starts with SELECT"), string::npos);
    EXPECT_NE(refusal("").find("nothing was asked"), string::npos);
    EXPECT_NE(refusal("SELECT COUNT()").find("names no target"), string::npos);
}

TEST(XMQ_StateQuery, refusesAnUnknownTargetAndNamesTheOnesThereAre)
{
    const auto message = refusal("SELECT COUNT(things)");
    EXPECT_NE(message.find("'things' is not a count target"), string::npos) << message;
    EXPECT_NE(message.find("clients, subscriptions and topics"), string::npos) << message;
}

TEST(XMQ_StateQuery, refusesAFieldTheTargetDoesNotHave)
{
    const auto message = refusal("SELECT COUNT(subscriptions) WHERE queue_depth = 1");
    EXPECT_NE(message.find("not a field of subscriptions"), string::npos) << message;
    EXPECT_NE(message.find("filter and client_id"), string::npos) << message;

    const auto clients = refusal("SELECT COUNT(clients) WHERE topic = 'a'");
    EXPECT_NE(clients.find("not a field of clients"), string::npos) << clients;
    EXPECT_NE(clients.find("client_id, listener, connected"), string::npos) << clients;
}

TEST(XMQ_StateQuery, refusesAValueOfTheWrongType)
{
    EXPECT_NE(refusal("SELECT COUNT(clients) WHERE connected = 1").find("true or false"), string::npos);
    EXPECT_NE(refusal("SELECT COUNT(clients) WHERE queue_depth = 'many'").find("number was expected"), string::npos);
    EXPECT_NE(refusal("SELECT COUNT(clients) WHERE client_id = sensor-1").find("quoted"), string::npos);
    EXPECT_NE(refusal("SELECT COUNT(clients) WHERE client_id = 'unfinished").find("not closed"), string::npos);
}

TEST(XMQ_StateQuery, refusesAComparisonTheFieldCannotMake)
{
    const auto topic = refusal("SELECT COUNT(topics) WHERE topic LIKE 's/%'");
    EXPECT_NE(topic.find("LIKE would mean a different thing"), string::npos) << topic;

    EXPECT_NE(refusal("SELECT COUNT(clients) WHERE connected LIKE 'true'").find("LIKE is not available"), string::npos);
    EXPECT_NE(refusal("SELECT COUNT(clients) WHERE queue_depth LIKE '1'").find("LIKE is not available"), string::npos);
    EXPECT_NE(refusal("SELECT COUNT(clients) WHERE queue_depth > 'x'").find("number was expected"), string::npos);
    EXPECT_NE(refusal("SELECT COUNT(clients) WHERE connected > false").find("compare with = or <>"), string::npos);
}

TEST(XMQ_StateQuery, refusesADanglingClause)
{
    EXPECT_NE(refusal("SELECT COUNT(clients) WHERE").find("WHERE is followed by a condition"), string::npos);
    EXPECT_NE(refusal("SELECT COUNT(clients) WHERE connected = true AND").find("WHERE is followed by a condition"),
              string::npos);
    EXPECT_NE(refusal("SELECT COUNT(clients) WHERE connected = true OR connected = false")
                  .find("conditions are joined with AND"),
              string::npos);
    EXPECT_NE(refusal("SELECT COUNT(clients) FROM clients").find("the only clause is WHERE"), string::npos);
}

TEST(XMQ_StateQuery, clientsMatchTextListenerAndNumbers)
{
    const auto query = parse("SELECT COUNT(clients) WHERE client_id LIKE 'sensor-%' AND connected = true "
                             "AND clean_session = false AND queue_depth >= 3 AND listener = '1883'");

    EXPECT_TRUE(query.matchesClient("sensor-7", "tcp:1883", true, false, 3));
    EXPECT_TRUE(query.matchesClient("sensor-7", "tcp:1883", true, false, 9));
    EXPECT_FALSE(query.matchesClient("sensor-7", "tcp:1883", true, false, 2)) << "queue_depth >= 3";
    EXPECT_FALSE(query.matchesClient("sensor-7", "tcp:1884", true, false, 3)) << "another listener";
    EXPECT_FALSE(query.matchesClient("pump-7", "tcp:1883", true, false, 3)) << "another client";
    EXPECT_FALSE(query.matchesClient("sensor-7", "tcp:1883", false, false, 3)) << "not connected";
    EXPECT_FALSE(query.matchesClient("sensor-7", "tcp:1883", true, true, 3)) << "clean session";
}

TEST(XMQ_StateQuery, listenerAcceptsTheKeyItsWordingAndItsPortOrPath)
{
    const auto byKey = parse("SELECT COUNT(clients) WHERE listener = 'tcp:1883'");
    const auto byName = parse("SELECT COUNT(clients) WHERE listener = 'port 1883'");
    const auto byPort = parse("SELECT COUNT(clients) WHERE listener = '1883'");
    for (const auto& query: {byKey, byName, byPort})
    {
        EXPECT_TRUE(query.matchesClient("a", "tcp:1883", true, true, 0));
        EXPECT_FALSE(query.matchesClient("a", "tcp:1884", true, true, 0));
    }

    const auto byPath = parse("SELECT COUNT(clients) WHERE listener = '/run/xmq/xmq.sock'");
    EXPECT_TRUE(byPath.matchesClient("a", "unix:/run/xmq/xmq.sock", true, true, 0));
    EXPECT_FALSE(byPath.matchesClient("a", "tcp:1883", true, true, 0));

    // A session with no connection has no listener, and no listener criterion matches it.
    const auto anyListener = parse("SELECT COUNT(clients) WHERE listener <> 'tcp:1883'");
    EXPECT_TRUE(anyListener.matchesClient("a", "tcp:1884", true, true, 0));
    EXPECT_FALSE(anyListener.matchesClient("a", "tcp:1883", true, true, 0));
}

TEST(XMQ_StateQuery, subscriptionsMatchTheFilterTextAndTheClient)
{
    const auto query = parse("SELECT COUNT(subscriptions) WHERE filter = 'sensors/#' AND client_id <> 'other'");
    EXPECT_TRUE(query.matchesSubscription("sensors/#", "sensor-1"));
    EXPECT_FALSE(query.matchesSubscription("sensors/+/temperature", "sensor-1")) << "another filter";
    EXPECT_FALSE(query.matchesSubscription("sensors/#", "other"));

    const auto like = parse("SELECT COUNT(subscriptions) WHERE filter LIKE 'sensors/%'");
    EXPECT_TRUE(like.matchesSubscription("sensors/+/temperature", "a"));
    EXPECT_FALSE(like.matchesSubscription("pumps/#", "a"));
}

TEST(XMQ_StateQuery, topicsMatchAsMqttFilters)
{
    const auto tree = parse("SELECT COUNT(topics) WHERE topic = 'sites/#'");
    EXPECT_TRUE(tree.matchesTopic("sites/one"));
    EXPECT_TRUE(tree.matchesTopic("sites/one/two"));
    EXPECT_FALSE(tree.matchesTopic("pumps/one"));

    const auto oneLevel = parse("SELECT COUNT(topics) WHERE topic = 'sites/+'");
    EXPECT_TRUE(oneLevel.matchesTopic("sites/one"));
    EXPECT_FALSE(oneLevel.matchesTopic("sites/one/two")) << "'+' takes exactly one level";

    const auto except = parse("SELECT COUNT(topics) WHERE topic <> 'sites/#'");
    EXPECT_FALSE(except.matchesTopic("sites/one"));
    EXPECT_TRUE(except.matchesTopic("pumps/one"));
}

TEST(XMQ_StateQuery, likeMatchesAnIdPrefix)
{
    const auto query = parse("SELECT COUNT(clients) WHERE client_id LIKE 'state-query-publisher-1%'");
    EXPECT_TRUE(query.matchesClient("state-query-publisher-1", "", true, true, 0));
    EXPECT_TRUE(query.matchesClient("state-query-publisher-10", "", true, true, 0));
    EXPECT_FALSE(query.matchesClient("state-query-publisher-2", "", true, true, 0));
}
