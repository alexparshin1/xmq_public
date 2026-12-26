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
#include <fstream>
#include <string>
#include <thread>
#include <vector>

using namespace std;
using namespace std::chrono_literals;
using namespace sptk;
using namespace xmq;

namespace {

/**
 * @brief The epoch seconds of a moment, measured once per call.
 */
uint64_t nowSeconds()
{
    return static_cast<uint64_t>(chrono::duration_cast<chrono::seconds>(
                                     chrono::system_clock::now().time_since_epoch()).count());
}

/**
 * @brief A unique directory under the temp directory, removed with the test.
 */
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

/**
 * @brief Waits until the predicate holds or the deadline passes.
 */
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

/**
 * @brief Counts the non-empty lines of a file, or zero when it does not exist.
 */
size_t lineCount(const filesystem::path& path)
{
    ifstream input(path, ios::binary);
    if (!input)
    {
        return 0;
    }
    size_t count = 0;
    string line;
    while (getline(input, line))
    {
        if (!line.empty())
        {
            ++count;
        }
    }
    return count;
}

/**
 * @brief Writes raw JSON-lines text into a file, as if the sampler had recorded it.
 */
void writeFile(const filesystem::path& path, const vector<string>& lines)
{
    ofstream output(path, ios::binary | ios::trunc);
    for (const auto& line: lines)
    {
        output << line << "\n";
    }
}

/**
 * @brief One recorded sample rendered by hand, for the retention tests.
 */
string sampleLine(const uint64_t timestamp, const bool withBroker)
{
    string line = "{\"timestamp\":" + to_string(timestamp) + "," +
                  "\"cpu_percent_total\":1.00,\"cpu_percent_process\":0.50," +
                  "\"memory_used\":1,\"memory_available\":2,\"memory_used_by_process\":3";
    if (withBroker)
    {
        line += ",\"clients_connected\":4,\"messages_sent\":5";
    }
    return line + "}";
}

} // namespace

/**
 * @brief The sampler writes what the provider gives, and read() gives it back oldest first.
 */
TEST(MetricsHistoryTests, RecordsSamplesAndReadsThemOldestFirst)
{
    HistoryTestDirectory directory("records");
    const auto path = directory.file("metrics-history.jsonl");

    BrokerMetrics counters;
    counters.clientsConnected = 7;
    counters.messagesSent = 42;
    auto history = make_unique<MetricsHistory>([&counters] { return optional<BrokerMetrics> {counters}; });

    HistoryConfig config;
    config.enabled = true;
    config.path = path.string();
    config.keepHours = 72;
    config.intervalSeconds = 1;
    history->apply(config);
    ASSERT_TRUE(history->active());

    // Two full intervals plus the thread's first wait: at least two samples must be on disk.
    ASSERT_TRUE(waitFor([&] { return lineCount(path) >= 2; }, 10s)) << "the sampler did not record samples";

    history->apply(HistoryConfig {});
    EXPECT_FALSE(history->active());

    vector<MetricsSample> samples;
    MetricsHistory::read(path, 24, samples);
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
        // The host figures are always recorded, because the process was running.
        EXPECT_GT(sample.host.m_memoryUsed + sample.host.m_memoryAvailable, 0U);
    }
}

/**
 * @brief A provider with nothing to say - MQTT stopped - still records the host figures.
 */
TEST(MetricsHistoryTests, BrokerFieldsAreAbsentWhileTheProviderHasNothing)
{
    HistoryTestDirectory directory("no-broker");
    const auto path = directory.file("metrics-history.jsonl");

    auto history = make_unique<MetricsHistory>([] { return optional<BrokerMetrics> {}; });

    HistoryConfig config;
    config.enabled = true;
    config.path = path.string();
    config.keepHours = 72;
    config.intervalSeconds = 1;
    history->apply(config);
    ASSERT_TRUE(history->active());
    ASSERT_TRUE(waitFor([&] { return lineCount(path) >= 1; }, 10s));

    history->apply(HistoryConfig {});

    vector<MetricsSample> samples;
    MetricsHistory::read(path, 24, samples);
    ASSERT_FALSE(samples.empty());
    for (const auto& sample: samples)
    {
        EXPECT_FALSE(sample.broker.has_value());
    }
}

/**
 * @brief The retention prunes what the window cut, when the sampler starts over an old file.
 */
TEST(MetricsHistoryTests, RetentionPrunesOldSamplesAtStart)
{
    HistoryTestDirectory directory("retention");
    const auto path = directory.file("metrics-history.jsonl");

    const auto now = chrono::system_clock::now();
    const auto oldTimestamp = nowSeconds() - 2 * 3600; // two hours old
    const auto recentTimestamp = nowSeconds() - 60;    // one minute old
    writeFile(path, {sampleLine(oldTimestamp, true), sampleLine(recentTimestamp, true)});

    auto history = make_unique<MetricsHistory>([] { return optional<BrokerMetrics> {}; });
    HistoryConfig config;
    config.enabled = true;
    config.path = path.string();
    config.keepHours = 1; // only the last hour survives
    config.intervalSeconds = 3600; // the thread waits an hour before its first sample
    history->apply(config);
    ASSERT_TRUE(history->active());

    // The prune runs at the start of the thread; give it a moment and read the file directly.
    ASSERT_TRUE(waitFor([&] {
                            ifstream input(path, ios::binary);
                            string    line;
                            while (getline(input, line))
                            {
                                if (line.find(to_string(oldTimestamp)) != string::npos)
                                {
                                    return false;
                                }
                            }
                            return true;
                        }, 5s)) << "the old sample was not pruned";

    history->apply(HistoryConfig {});

    vector<MetricsSample> samples;
    MetricsHistory::read(path, 24, samples);
    ASSERT_FALSE(samples.empty());
    for (const auto& sample: samples)
    {
        EXPECT_GE(sample.timestamp, nowSeconds() - 3600);
    }
}

/**
 * @brief read() takes the window from the file: an hour of hours keeps an hour of samples.
 */
TEST(MetricsHistoryTests, ReadWindowCutsOlderSamples)
{
    HistoryTestDirectory directory("window");
    const auto path = directory.file("metrics-history.jsonl");

    const auto now = chrono::system_clock::now();
    writeFile(path, {
                        sampleLine(nowSeconds() - 5 * 3600, true),
                        sampleLine(nowSeconds() - 2 * 3600, true),
                        sampleLine(nowSeconds() - 30 * 60, true),
                    });

    vector<MetricsSample> samples;
    MetricsHistory::read(path, 3, samples);
    ASSERT_EQ(2U, samples.size());
    for (const auto& sample: samples)
    {
        EXPECT_GE(sample.timestamp, nowSeconds() - 3 * 3600);
    }
}

/**
 * @brief A missing or unreadable file is an empty history, not an error.
 */
TEST(MetricsHistoryTests, MissingFileReadsEmpty)
{
    HistoryTestDirectory directory("missing");
    vector<MetricsSample> samples;
    MetricsHistory::read(directory.file("absent.jsonl"), 24, samples);
    EXPECT_TRUE(samples.empty());
}

/**
 * @brief apply() with an empty configuration stops the thread and the file stops growing.
 */
TEST(MetricsHistoryTests, DisablingStopsTheThread)
{
    HistoryTestDirectory directory("disable");
    const auto path = directory.file("metrics-history.jsonl");

    auto history = make_unique<MetricsHistory>([] { return optional<BrokerMetrics> {}; });
    HistoryConfig config;
    config.enabled = true;
    config.path = path.string();
    config.keepHours = 72;
    config.intervalSeconds = 1;
    history->apply(config);
    ASSERT_TRUE(history->active());
    ASSERT_TRUE(waitFor([&] { return lineCount(path) >= 1; }, 10s));

    history->apply(HistoryConfig {});
    EXPECT_FALSE(history->active());

    const auto count = lineCount(path);
    this_thread::sleep_for(3s);
    EXPECT_EQ(count, lineCount(path)) << "the file grew after the history was disabled";
}