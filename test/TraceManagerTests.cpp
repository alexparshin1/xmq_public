/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "server/TraceManager.h"

#include "base/AckMessage.h"
#include "base/ReasonCode.h"
#include "base/Topic.h"
#include "common/DirectoryNames.h"
#include "common/mqtt/PublishMessage.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <thread>

using namespace std;
using namespace std::chrono_literals;
using namespace sptk;
using namespace xmq;

namespace {

class TraceTestDirectory
{
public:
    explicit TraceTestDirectory(const string& label)
    {
        static atomic<unsigned long long> counter {0};
        m_path = DirectoryNames::tempDirectory() /
                 ("xmq_trace_test_" + label + "_" + to_string(counter.fetch_add(1)));
        error_code ignored;
        filesystem::remove_all(m_path, ignored);
        filesystem::create_directories(m_path, ignored);
    }

    ~TraceTestDirectory()
    {
        error_code ignored;
        filesystem::remove_all(m_path, ignored);
    }

    [[nodiscard]] const filesystem::path& path() const { return m_path; }

private:
    filesystem::path m_path;
};

bool waitFor(const function<bool()>& condition, const chrono::seconds timeout = 10s)
{
    const auto deadline = chrono::steady_clock::now() + timeout;
    while (chrono::steady_clock::now() < deadline)
    {
        if (condition())
        {
            return true;
        }
        this_thread::sleep_for(50ms);
    }
    return false;
}

mqtt::PublishMessage publishTo(TopicManager& topics, const string& topicName, const string& payload,
                               const int id, const Qos qos = Qos::Qos1)
{
    mqtt::PublishMessage message(topics.getTopic(topicName), payload, id, false);
    message.setId(static_cast<MessageId>(id));
    message.setQos(qos);
    return message;
}

TraceFilter filterFor(const string& clientId, const string& topicFilter, const string& packetTypes,
                      const int maxSeconds = 60, const int maxBytes = 65536)
{
    TraceFilter filter;
    filter.clientId = clientId;
    filter.topicFilter = topicFilter;
    filter.packetTypes = packetTypes;
    filter.maxSeconds = maxSeconds;
    filter.maxBytes = maxBytes;
    return filter;
}

} // namespace

TEST(TraceManagerTests, RecordsMatchingPublishPacketsAndFilters)
{
    TraceTestDirectory directory("filters");
    TraceManager manager(directory.path());
    EXPECT_FALSE(manager.tracing());

    const auto view = manager.start(filterFor("pub1", "sensors/#", "PUBLISH"));
    EXPECT_TRUE(manager.tracing());
    EXPECT_TRUE(view.active);
    EXPECT_TRUE(view.id.starts_with("trace-")) << view.id;
    EXPECT_EQ("PUBLISH", view.packetTypes);
    EXPECT_EQ("pub1", view.clientId);
    EXPECT_EQ("sensors/#", view.topicFilter);
    EXPECT_NE(string::npos, view.fileName.find(view.id));

    TopicManager topics;
    const auto matching = publishTo(topics, "sensors/room1", "hello", 7);
    manager.recordMessage(TraceDirection::Inbound, "pub1", matching);
    manager.recordMessage(TraceDirection::Inbound, "pub2", matching);
    const auto otherTopic = publishTo(topics, "other/room", "no", 8);
    manager.recordMessage(TraceDirection::Inbound, "pub1", otherTopic);

    const auto stopped = manager.stop(view.id);
    EXPECT_FALSE(stopped.active);
    EXPECT_EQ("user", stopped.endReason);
    EXPECT_GT(stopped.endedAt, 0);
    EXPECT_GT(stopped.bytesWritten, 0);
    EXPECT_EQ(1, stopped.packetsWritten);
    EXPECT_FALSE(manager.tracing());

    string fileName;
    const string content = manager.download(view.id, fileName);
    EXPECT_EQ(view.fileName, fileName);
    EXPECT_NE(string::npos, content.find(" in client='pub1' PUBLISH topic='sensors/room1' id=7 qos=1 "
                                         "retain=0 dup=0 payload=5 bytes \"hello\""))
        << content;
    EXPECT_EQ(string::npos, content.find("pub2")) << content;
    EXPECT_EQ(string::npos, content.find("other/room")) << content;

    EXPECT_EQ(1U, manager.list().size());
    const auto listed = manager.get(view.id);
    ASSERT_TRUE(listed.has_value());
    EXPECT_FALSE(listed->active);
    EXPECT_TRUE(filesystem::exists(directory.path() / view.fileName));

    manager.remove(view.id);
    EXPECT_FALSE(manager.get(view.id).has_value());
    EXPECT_FALSE(filesystem::exists(directory.path() / view.fileName));
    EXPECT_EQ(0U, manager.list().size());
}

TEST(TraceManagerTests, RecordsOutboundPacketsAndPacketTypeFilter)
{
    TraceTestDirectory directory("outbound");
    TraceManager manager(directory.path());
    TopicManager topics;

    const auto view = manager.start(filterFor("c1", "", "CONNACK,PUBLISH,PUBACK,DISCONNECT"));
    const auto publish = publishTo(topics, "t/one", "body", 9);
    manager.recordSimple(TraceDirection::Outbound, "c1", Message::Type::ConnectAck,
                         "reason=Success session_present=0");
    manager.recordMessage(TraceDirection::Outbound, "c1", publish);
    manager.recordOutboundAck("c1", &publish, ReasonCode::Success);
    manager.recordSimple(TraceDirection::Outbound, "c1", Message::Type::Disconnect, "reason=Normal");
    AckMessage ping(Message::Type::PingReq, 0);
    manager.recordMessage(TraceDirection::Inbound, "c1", ping);

    const auto stopped = manager.stop(view.id);
    EXPECT_EQ(4, stopped.packetsWritten);

    string fileName;
    const string content = manager.download(view.id, fileName);
    EXPECT_NE(string::npos, content.find(" out client='c1' CONNACK reason=Success session_present=0")) << content;
    EXPECT_NE(string::npos, content.find(" out client='c1' PUBLISH topic='t/one'")) << content;
    EXPECT_NE(string::npos, content.find(" out client='c1' PUBACK id=9")) << content;
    EXPECT_NE(string::npos, content.find(" out client='c1' DISCONNECT reason=Normal")) << content;
    // PINGREQ is not in the packet type filter.
    EXPECT_EQ(string::npos, content.find("PINGREQ")) << content;
}

TEST(TraceManagerTests, StopsAtItsSizeLimit)
{
    TraceTestDirectory directory("size");
    TraceManager manager(directory.path());
    TopicManager topics;
    const auto view = manager.start(filterFor("", "", "PUBLISH", 60, TraceManager::MinimumBytes));
    const string payload(200, 'x');
    const auto publish = publishTo(topics, "t", payload, 1);

    for (int index = 0; index < 100 && manager.tracing(); ++index)
    {
        manager.recordMessage(TraceDirection::Inbound, "c1", publish);
    }

    const auto stopped = manager.get(view.id);
    ASSERT_TRUE(stopped.has_value());
    EXPECT_FALSE(stopped->active);
    EXPECT_EQ("size", stopped->endReason);
    EXPECT_LE(stopped->bytesWritten, TraceManager::MinimumBytes);
    EXPECT_GE(stopped->droppedPackets, 1);
    EXPECT_FALSE(manager.tracing());

    string fileName;
    const string content = manager.download(view.id, fileName);
    EXPECT_LE(static_cast<int>(content.size()), TraceManager::MinimumBytes);
    EXPECT_NE(string::npos, content.find("PUBLISH"));
}

TEST(TraceManagerTests, StopsAtItsDurationLimit)
{
    TraceTestDirectory directory("duration");
    TraceManager manager(directory.path());
    const auto view = manager.start(filterFor("", "", "PUBLISH", TraceManager::MinimumSeconds));

    ASSERT_TRUE(waitFor([&]
    {
        const auto current = manager.get(view.id);
        return current && !current->active;
    }, 10s)) << "the recording did not stop at its duration limit";
    const auto stopped = manager.get(view.id);
    ASSERT_TRUE(stopped.has_value());
    EXPECT_EQ("duration", stopped->endReason);
    EXPECT_FALSE(manager.tracing());
}

TEST(TraceManagerTests, ValidatesTheFiltersAndLimits)
{
    const auto refused = [](const TraceFilter& filter)
    {
        try
        {
            TraceManager::validateFilter(filter);
        }
        catch (const invalid_argument& error)
        {
            return string(error.what());
        }
        return string();
    };

    EXPECT_NE(string::npos, refused(filterFor("", "", "PUBLISH", 4)).find("max_seconds"));
    EXPECT_NE(string::npos, refused(filterFor("", "", "PUBLISH", 86401)).find("max_seconds"));
    EXPECT_NE(string::npos, refused(filterFor("", "", "PUBLISH", 60, 1023)).find("max_bytes"));
    EXPECT_NE(string::npos, refused(filterFor("", "", "NOT_A_TYPE")).find("packet_types"));
    EXPECT_NE(string::npos, refused(filterFor("", "a/#/b", "PUBLISH")).find("topic_filter"));
    EXPECT_EQ(string(), refused(filterFor("", "sensors/+/temp", "PUBLISH")));
    EXPECT_EQ(string(), refused(filterFor("", "", "")));
}

TEST(TraceManagerTests, KeepsTheRecordingListAndFileAcrossRestart)
{
    TraceTestDirectory directory("restart");
    string id;
    string fileName;
    {
        TraceManager manager(directory.path());
        const auto view = manager.start(filterFor("", "", "PUBLISH"));
        id = view.id;
        fileName = view.fileName;
        TopicManager topics;
        const auto publish = publishTo(topics, "kept/topic", "survives", 3);
        manager.recordMessage(TraceDirection::Inbound, "c1", publish);
    }

    TraceManager restarted(directory.path());
    EXPECT_FALSE(restarted.tracing());
    const auto listed = restarted.get(id);
    ASSERT_TRUE(listed.has_value());
    EXPECT_FALSE(listed->active);
    EXPECT_EQ("server_stopped", listed->endReason);
    EXPECT_GT(listed->endedAt, 0);

    string downloadedName;
    const string content = restarted.download(id, downloadedName);
    EXPECT_EQ(fileName, downloadedName);
    EXPECT_NE(string::npos, content.find("PUBLISH topic='kept/topic'")) << content;
    EXPECT_TRUE(filesystem::exists(directory.path() / fileName));
}

TEST(TraceManagerTests, AnUnknownIdIsRefused)
{
    TraceTestDirectory directory("unknown");
    TraceManager manager(directory.path());
    EXPECT_THROW(manager.stop("trace-missing"), Exception);
    EXPECT_THROW(manager.remove("trace-missing"), Exception);
    string fileName;
    EXPECT_THROW(manager.download("trace-missing", fileName), Exception);
}
