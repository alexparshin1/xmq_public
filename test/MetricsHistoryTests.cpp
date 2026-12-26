/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "server/MetricsHistory.h"
#include "common/DirectoryNames.h"

#include <gtest/gtest.h>
#include <sptk5/LogPriority.h>
#include <sptk5/Logger.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

using namespace std;
using namespace std::chrono_literals;
using namespace sptk;
using namespace xmq;

namespace {

uint64_t nowSeconds()
{
    return static_cast<uint64_t>(chrono::duration_cast<chrono::seconds>(
                                     chrono::system_clock::now().time_since_epoch()).count());
}

class HistoryTestDirectory
{
public:
    explicit HistoryTestDirectory(const string& label)
    {
        static atomic<unsigned long long> counter {0};
        const auto suffix = to_string(counter.fetch_add(1));
        m_path = DirectoryNames::tempDirectory() / ("xmq_history_test_" + label + "_" + suffix);
        error_code ignored;
        filesystem::remove_all(m_path, ignored);
        filesystem::create_directories(m_path, ignored);
    }

    ~HistoryTestDirectory()
    {
        error_code ignored;
        filesystem::remove_all(m_path, ignored);
    }

    [[nodiscard]] const filesystem::path& path() const { return m_path; }
    [[nodiscard]] filesystem::path file(const string& name) const { return m_path / name; }

private:
    filesystem::path m_path;
};

shared_ptr<DatabaseConnectionPool> openDatabase(const filesystem::path& file)
{
    return make_shared<DatabaseConnectionPool>(DirectoryNames::sqliteUri(file), 2);
}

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

uint64_t rowCount(DatabaseConnectionPool& database)
{
    const AutoDatabaseConnection connection(database);
    Query                        query(connection.connection(),
                                      "SELECT count(*) AS count FROM xmq_metric_history");
    query.open();
    const auto count = query.eof() ? uint64_t {0} : static_cast<uint64_t>(query["count"].asInteger());
    query.close();
    return count;
}

uint64_t rowCountAt(DatabaseConnectionPool& database, const uint64_t timestamp)
{
    const AutoDatabaseConnection connection(database);
    Query                        query(connection.connection(),
                                      "SELECT count(*) AS count FROM xmq_metric_history WHERE ts = :ts");
    query.param("ts") = static_cast<int64_t>(timestamp);
    query.open();
    const auto count = query.eof() ? uint64_t {0} : static_cast<uint64_t>(query["count"].asInteger());
    query.close();
    return count;
}

MetricsSample makeSample(const uint64_t timestamp, const bool withBroker = true)
{
    MetricsSample sample;
    sample.timestamp = timestamp;
    if (withBroker)
    {
        BrokerMetrics broker;
        broker.clientsConnected = 7;
        broker.messagesSent = 42;
        broker.publishReceived = 100;
        broker.publishSent = 90;
        broker.publishDropped = 3;
        broker.queueSend = 5;
        broker.queueDelivery = 2;
        broker.messagesReceived = 120;
        broker.bytesReceived = 5000000000ULL;
        broker.bytesSent = 4000000000ULL;
        sample.broker = broker;
    }
    sample.host.m_available = true;
    sample.host.m_cpuPercentTotal = 12.5;
    sample.host.m_cpuPercentProcess = 3.25;
    sample.host.m_memoryUsed = 11952214016ULL;       // above 2^31: the column is 64-bit
    sample.host.m_memoryAvailable = 21088518144ULL;
    sample.host.m_memoryUsedByProcess = 51634176;
    return sample;
}

} // namespace

/**
 * @brief The sampler writes rows into the configuration database and read() gives them back
 * oldest first.
 */
TEST(MetricsHistoryTests, RecordsSamplesIntoTheConfigurationDatabaseAndReadsThemOldestFirst)
{
    HistoryTestDirectory       directory("records");
    const auto                 database = openDatabase(directory.file("xmq_users.db"));
    const string               nodeId = "node-a";

    BrokerMetrics counters;
    counters.clientsConnected = 7;
    counters.messagesSent = 42;
    auto history = make_unique<MetricsHistory>([&counters] { return optional<BrokerMetrics> {counters}; });

    HistoryConfig config;
    config.enabled = true;
    config.database = database;
    config.nodeId = nodeId;
    config.intervalSeconds = 1;
    history->apply(config);
    ASSERT_TRUE(history->active()) << history->lastError();

    ASSERT_TRUE(waitFor([&] { return rowCount(*database) >= 2; }, 10s)) << "the sampler did not record rows";

    history->apply(HistoryConfig {});
    EXPECT_FALSE(history->active());

    vector<MetricsSample> samples;
    MetricsHistory::read(database, nodeId, 24, samples);
    ASSERT_GE(samples.size(), 2U);
    for (size_t index = 1; index < samples.size(); ++index)
    {
        EXPECT_GE(samples[index].timestamp, samples[index - 1].timestamp);
    }
    for (const auto& sample: samples)
    {
        ASSERT_TRUE(sample.broker.has_value());
        EXPECT_EQ(7U, sample.broker->clientsConnected);
        EXPECT_EQ(42U, sample.broker->messagesSent);
        EXPECT_TRUE(sample.host.m_available);
        EXPECT_GT(sample.host.m_memoryUsed + sample.host.m_memoryAvailable, 0U);
    }
}

/**
 * @brief A provider with nothing to say - MQTT stopped - records the host figures and NULL
 * broker columns.
 */
TEST(MetricsHistoryTests, BrokerColumnsAreNullWhileTheProviderHasNothing)
{
    HistoryTestDirectory       directory("no-broker");
    const auto                 database = openDatabase(directory.file("xmq_users.db"));
    const string               nodeId = "node-a";

    MetricsHistory::createSchema(database);
    auto history = make_unique<MetricsHistory>([] { return optional<BrokerMetrics> {}; });
    HistoryConfig config;
    config.enabled = true;
    config.database = database;
    config.nodeId = nodeId;
    config.intervalSeconds = 1;
    history->apply(config);
    ASSERT_TRUE(history->active()) << history->lastError();
    ASSERT_TRUE(waitFor([&] { return rowCount(*database) >= 1; }, 10s));

    history->apply(HistoryConfig {});

    vector<MetricsSample> samples;
    MetricsHistory::read(database, nodeId, 24, samples);
    ASSERT_FALSE(samples.empty());
    for (const auto& sample: samples)
    {
        EXPECT_FALSE(sample.broker.has_value());
        EXPECT_TRUE(sample.host.m_available);
    }
}

/**
 * @brief Retention removes rows older than 24 hours by their timestamp, on start and after
 * samples.
 */
TEST(MetricsHistoryTests, RetentionPrunesRowsOlderThanTwentyFourHours)
{
    HistoryTestDirectory       directory("retention");
    const auto                 database = openDatabase(directory.file("xmq_users.db"));
    const string               nodeId = "node-a";

    const auto now = nowSeconds();
    const auto oldTimestamp = now - 25 * 3600; // outside the 24-hour window
    const auto recentTimestamp = now - 60;
    MetricsHistory::createSchema(database);
    MetricsHistory::append(database, nodeId, makeSample(oldTimestamp));
    MetricsHistory::append(database, nodeId, makeSample(recentTimestamp));

    auto history = make_unique<MetricsHistory>([] { return optional<BrokerMetrics> {}; });
    HistoryConfig config;
    config.enabled = true;
    config.database = database;
    config.nodeId = nodeId;
    config.intervalSeconds = 3600; // the thread waits an hour before its first new sample
    history->apply(config);
    ASSERT_TRUE(history->active()) << history->lastError();

    // The prune runs at the start of the thread; wait for the old row to disappear.
    ASSERT_TRUE(waitFor([&] { return rowCountAt(*database, oldTimestamp) == 0; }, 5s))
        << "the old row was not pruned";
    history->apply(HistoryConfig {});

    vector<MetricsSample> samples;
    MetricsHistory::read(database, nodeId, 48, samples);
    ASSERT_EQ(1U, samples.size());
    EXPECT_EQ(recentTimestamp, samples[0].timestamp);
}

/**
 * @brief read() takes the window from the table: a requested number of hours cuts older rows.
 */
TEST(MetricsHistoryTests, ReadWindowCutsOlderRows)
{
    HistoryTestDirectory       directory("window");
    const auto                 database = openDatabase(directory.file("xmq_users.db"));
    const string               nodeId = "node-a";

    const auto now = nowSeconds();
    MetricsHistory::createSchema(database);
    MetricsHistory::append(database, nodeId, makeSample(now - 5 * 3600));
    MetricsHistory::append(database, nodeId, makeSample(now - 2 * 3600));
    MetricsHistory::append(database, nodeId, makeSample(now - 30 * 60));

    vector<MetricsSample> samples;
    MetricsHistory::read(database, nodeId, 3, samples);
    ASSERT_EQ(2U, samples.size());
    for (const auto& sample: samples)
    {
        EXPECT_GE(sample.timestamp, now - 3 * 3600);
    }
}

/**
 * @brief Rows of one node do not leak into another node's history in a shared database.
 */
TEST(MetricsHistoryTests, RowsAreSeparatedByNodeId)
{
    HistoryTestDirectory       directory("nodes");
    const auto                 database = openDatabase(directory.file("xmq_users.db"));
    const auto                 now = nowSeconds();

    MetricsHistory::createSchema(database);
    auto first = makeSample(now - 60);
    first.broker->clientsConnected = 11;
    auto second = makeSample(now - 60);
    second.broker->clientsConnected = 22;
    MetricsHistory::append(database, "node-a", first);
    MetricsHistory::append(database, "node-b", second);

    vector<MetricsSample> samples;
    MetricsHistory::read(database, "node-a", 24, samples);
    ASSERT_EQ(1U, samples.size());
    EXPECT_EQ(11U, samples[0].broker->clientsConnected);

    MetricsHistory::read(database, "node-b", 24, samples);
    ASSERT_EQ(1U, samples.size());
    EXPECT_EQ(22U, samples[0].broker->clientsConnected);
}

/**
 * @brief A committed row survives closing the database and opening it again, as a broker
 * restart or a system crash would.
 */
TEST(MetricsHistoryTests, CommittedRowsSurviveReopeningTheDatabase)
{
    HistoryTestDirectory       directory("durable");
    const auto                 file = directory.file("xmq_users.db");
    const string               nodeId = "node-a";
    const auto                 timestamp = nowSeconds() - 30;

    {
        const auto database = openDatabase(file);
        MetricsHistory::createSchema(database);
        MetricsHistory::append(database, nodeId, makeSample(timestamp));
    }

    const auto database = openDatabase(file);
    vector<MetricsSample> samples;
    MetricsHistory::read(database, nodeId, 24, samples);
    ASSERT_EQ(1U, samples.size());
    EXPECT_EQ(timestamp, samples[0].timestamp);
    ASSERT_TRUE(samples[0].broker.has_value());
    EXPECT_EQ(7U, samples[0].broker->clientsConnected);
    EXPECT_DOUBLE_EQ(12.5, samples[0].host.m_cpuPercentTotal);
    EXPECT_EQ(11952214016ULL, samples[0].host.m_memoryUsed);
    EXPECT_EQ(5000000000ULL, samples[0].broker->bytesReceived);
}

/**
 * @brief A missing table is an empty history, not an error.
 */
TEST(MetricsHistoryTests, MissingTableReadsEmpty)
{
    HistoryTestDirectory       directory("missing");
    const auto                 database = openDatabase(directory.file("empty.db"));
    vector<MetricsSample>      samples;
    MetricsHistory::read(database, "node-a", 24, samples);
    EXPECT_TRUE(samples.empty());
}

/**
 * @brief apply() with an empty configuration stops the thread and no further rows are written.
 */
TEST(MetricsHistoryTests, DisablingStopsTheThreadAndWrites)
{
    HistoryTestDirectory       directory("disable");
    const auto                 database = openDatabase(directory.file("xmq_users.db"));
    const string               nodeId = "node-a";

    auto history = make_unique<MetricsHistory>([] { return optional<BrokerMetrics> {}; });
    HistoryConfig config;
    config.enabled = true;
    config.database = database;
    config.nodeId = nodeId;
    config.intervalSeconds = 1;
    history->apply(config);
    ASSERT_TRUE(history->active()) << history->lastError();
    ASSERT_TRUE(waitFor([&] { return rowCount(*database) >= 1; }, 10s));

    history->apply(HistoryConfig {});
    EXPECT_FALSE(history->active());

    const auto count = rowCount(*database);
    this_thread::sleep_for(2500ms);
    EXPECT_EQ(count, rowCount(*database)) << "rows were written after the history was disabled";
}
