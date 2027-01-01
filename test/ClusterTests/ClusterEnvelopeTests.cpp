/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */

#include "base/MessageProperties.h"
#include "client/MqttClient.h"
#include "common/mqtt/PublishMessage.h"
#include "server/Cluster/ClusterEnvelope.h"

#include <gtest/gtest.h>

using namespace std;
using namespace sptk;
using namespace xmq;
using namespace xmq::cluster;

TEST(ClusterEnvelopeTests, roundTripsPublicationsWithProperties)
{
    auto message = make_shared<mqtt::PublishMessage>(client::MqttClient::getTopic("envelope/topic"), "payload-123", 0, true);
    message->setQos(Qos::Qos1);
    auto properties = make_shared<MessageProperties>();
    properties->setUserProperty("key", "value");
    properties->setProperty(Property::ContentType, "text/plain");
    message->setProperties(properties);

    ClusterEnvelopeWriter writer;
    writer.reset(42);
    ASSERT_TRUE(writer.canAppendPublish(*message));
    writer.appendPublish(*message, Qos::Qos1, true);
    ASSERT_EQ(1U, writer.itemCount());

    const auto payload = writer.takePayload();
    const string_view wire(payload.c_str(), payload.bytes());
    ClusterEnvelopeReader reader(wire);
    EXPECT_EQ(42U, reader.sequence());
    EXPECT_EQ(1U, reader.itemCount());

    ClusterEnvelopeEntry entry;
    ASSERT_TRUE(reader.next(entry));
    EXPECT_EQ(EnvelopeOperation::Publish, entry.m_operation);
    const auto& item = entry.m_publish;
    EXPECT_EQ("envelope/topic", item.m_topicName);
    EXPECT_EQ("payload-123", item.m_payload);
    EXPECT_EQ(Qos::Qos1, item.m_qos);
    EXPECT_TRUE(item.m_retain);
    ASSERT_EQ(properties->expectedSize(), item.m_properties.size());

    auto decoded = make_shared<MessageProperties>();
    decoded->read(reinterpret_cast<const uint8_t*>(item.m_properties.data()), item.m_properties.size());
    EXPECT_EQ("value", decoded->getUserProperty("key"));
    string_view contentType;
    EXPECT_TRUE(decoded->getProperty(Property::ContentType, contentType));
    EXPECT_EQ("text/plain", contentType);

    EXPECT_FALSE(reader.next(entry));
}

TEST(ClusterEnvelopeTests, roundTripsSubscriptionsAndSnapshotMarker)
{
    ClusterEnvelopeWriter writer;
    writer.reset(7);
    ASSERT_TRUE(writer.canAppendSnapshotMarker());
    writer.appendSnapshotMarker();
    ASSERT_TRUE(writer.canAppendSubscription("sensors/#"));
    writer.appendSubscribe("sensors/#");
    ASSERT_TRUE(writer.canAppendSubscription("sensors/temp"));
    writer.appendUnsubscribe("sensors/temp");

    const auto payload = writer.takePayload();
    ClusterEnvelopeReader reader(string_view(payload.c_str(), payload.bytes()));
    ClusterEnvelopeEntry  entry;

    ASSERT_TRUE(reader.next(entry));
    EXPECT_EQ(EnvelopeOperation::SubscriptionSnapshot, entry.m_operation);
    ASSERT_TRUE(reader.next(entry));
    EXPECT_EQ(EnvelopeOperation::Subscribe, entry.m_operation);
    EXPECT_EQ("sensors/#", entry.m_filter);
    ASSERT_TRUE(reader.next(entry));
    EXPECT_EQ(EnvelopeOperation::Unsubscribe, entry.m_operation);
    EXPECT_EQ("sensors/temp", entry.m_filter);
    EXPECT_FALSE(reader.next(entry));
}

TEST(ClusterEnvelopeTests, splitsByPayloadBound)
{
    auto message = make_shared<mqtt::PublishMessage>(client::MqttClient::getTopic("envelope/topic"), string(2000, 'x'));
    message->setQos(Qos::Qos1);

    ClusterEnvelopeWriter writer;
    writer.reset(1);
    size_t count = 0;
    while (writer.canAppendPublish(*message))
    {
        writer.appendPublish(*message, Qos::Qos1, false);
        ++count;
        if (writer.size() + ClusterEnvelopeWriter::publishEntrySize(*message) > ClusterEnvelopeWriter::MaxPayloadSize)
        {
            break;
        }
    }
    EXPECT_GT(count, 1U);
    EXPECT_LE(writer.size(), ClusterEnvelopeWriter::MaxPayloadSize);
}

TEST(ClusterEnvelopeTests, rejectsTruncatedPayload)
{
    const string wire("XE", 2);
    EXPECT_THROW(ClusterEnvelopeReader reader(wire), Exception);
}

TEST(ClusterEnvelopeTests, rejectsUnsupportedOperation)
{
    Buffer buffer;
    buffer.append(static_cast<uint8_t>(ClusterEnvelopeWriter::Magic & 0xFF));
    buffer.append(static_cast<uint8_t>((ClusterEnvelopeWriter::Magic >> 8) & 0xFF));
    buffer.append(static_cast<uint8_t>(ClusterEnvelopeWriter::Version));
    buffer.append(static_cast<uint8_t>(0));
    const uint8_t zero[4] {0, 0, 0, 0};
    const uint8_t one[4] {1, 0, 0, 0};
    buffer.append(zero, sizeof(zero));
    buffer.append(one, sizeof(one));
    buffer.append(static_cast<uint8_t>(99));

    const string_view wire(buffer.c_str(), buffer.bytes());
    ClusterEnvelopeReader reader(wire);
    ClusterEnvelopeEntry  entry;
    EXPECT_THROW(reader.next(entry), Exception);
}

TEST(ClusterEnvelopeTests, rejectsFutureEnvelopeVersion)
{
    Buffer buffer;
    buffer.append(static_cast<uint8_t>(ClusterEnvelopeWriter::Magic & 0xFF));
    buffer.append(static_cast<uint8_t>((ClusterEnvelopeWriter::Magic >> 8) & 0xFF));
    buffer.append(static_cast<uint8_t>(ClusterEnvelopeWriter::Version + 1));
    buffer.append(static_cast<uint8_t>(0));
    const uint8_t zero[4] {0, 0, 0, 0};
    buffer.append(zero, sizeof(zero));
    buffer.append(zero, sizeof(zero));

    const string_view wire(buffer.c_str(), buffer.bytes());
    EXPECT_THROW(ClusterEnvelopeReader reader(wire), Exception);
}
