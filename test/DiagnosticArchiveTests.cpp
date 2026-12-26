/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "server/DiagnosticArchive.h"
#include "server/Settings/Settings.h"
#include "common/DirectoryNames.h"

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using namespace std;
using namespace sptk;
using namespace xmq;

namespace {

class ArchiveTestDirectory
{
public:
    explicit ArchiveTestDirectory(const string& label)
    {
        static atomic<unsigned long long> counter {0};
        m_path = DirectoryNames::tempDirectory() /
                 ("xmq_diag_test_" + label + "_" + to_string(counter.fetch_add(1)));
        error_code ignored;
        filesystem::remove_all(m_path, ignored);
        filesystem::create_directories(m_path, ignored);
    }

    ~ArchiveTestDirectory()
    {
        error_code ignored;
        filesystem::remove_all(m_path, ignored);
    }

    [[nodiscard]] const filesystem::path& path() const { return m_path; }

private:
    filesystem::path m_path;
};

uint16_t read16(const string& data, const size_t offset)
{
    return static_cast<uint16_t>(static_cast<unsigned char>(data[offset]) |
                                 static_cast<unsigned char>(data[offset + 1]) << 8);
}

uint32_t read32(const string& data, const size_t offset)
{
    return static_cast<uint32_t>(static_cast<unsigned char>(data[offset]) |
                                 static_cast<unsigned char>(data[offset + 1]) << 8 |
                                 static_cast<unsigned char>(data[offset + 2]) << 16 |
                                 static_cast<unsigned char>(data[offset + 3]) << 24);
}

} // namespace

TEST(DiagnosticArchiveTests, PacksFilesIntoAStoredZipWithCentralDirectory)
{
    const vector<DiagnosticFile> files = {
        {"manifest.json", "{\"node\":\"node-a\"}"},
        {"logs/xmq_server.log", "line one\nline two\n"},
        {"metrics-history.jsonl", ""}
    };
    const auto zip = buildDiagnosticZip(files);
    ASSERT_GE(zip.size(), 22U);
    EXPECT_EQ('P', zip[0]);
    EXPECT_EQ('K', zip[1]);
    EXPECT_EQ(3, static_cast<unsigned char>(zip[2]));
    EXPECT_EQ(4, static_cast<unsigned char>(zip[3]));

    // Stored entries keep their bytes verbatim.
    EXPECT_NE(string::npos, zip.find("manifest.json"));
    EXPECT_NE(string::npos, zip.find("{\"node\":\"node-a\"}"));
    EXPECT_NE(string::npos, zip.find("logs/xmq_server.log"));
    EXPECT_NE(string::npos, zip.find("line one\nline two\n"));
    EXPECT_NE(string::npos, zip.find("metrics-history.jsonl"));

    const auto end = zip.size() - 22;
    EXPECT_EQ(0x06054b50U, read32(zip, end));
    EXPECT_EQ(3, read16(zip, end + 8));
    EXPECT_EQ(3, read16(zip, end + 10));
    const auto centralSize = read32(zip, end + 12);
    const auto centralOffset = read32(zip, end + 16);
    EXPECT_EQ(centralOffset + centralSize, end);

    size_t position = centralOffset;
    const vector<string> expectedNames = {"manifest.json", "logs/xmq_server.log", "metrics-history.jsonl"};
    for (const auto& name: expectedNames)
    {
        ASSERT_LE(position + 46, zip.size());
        EXPECT_EQ(0x02014b50U, read32(zip, position));
        EXPECT_EQ(0U, read16(zip, position + 10)); // stored
        const auto nameLength = read16(zip, position + 28);
        const auto extraLength = read16(zip, position + 30);
        const auto commentLength = read16(zip, position + 32);
        EXPECT_EQ(name, zip.substr(position + 46, nameLength));
        position += 46 + nameLength + extraLength + commentLength;
    }
    EXPECT_EQ(zip.size() - 22, position);
}

TEST(DiagnosticArchiveTests, AnEmptyFileListIsAnEmptyZip)
{
    const auto zip = buildDiagnosticZip({});
    ASSERT_EQ(22U, zip.size());
    EXPECT_EQ(0x06054b50U, read32(zip, 0));
    EXPECT_EQ(0, read16(zip, 8));
    EXPECT_EQ(0, read16(zip, 10));
}

TEST(DiagnosticArchiveTests, TailReadsWholeLinesAndMissingFileIsEmpty)
{
    ArchiveTestDirectory directory("tail");
    const auto path = directory.path() / "sample.log";
    {
        ofstream output(path, ios::binary);
        output << "line1\nline2\nline3\n";
    }
    EXPECT_EQ("line3\n", readDiagnosticFileTail(path, 8));
    EXPECT_EQ("line1\nline2\nline3\n", readDiagnosticFileTail(path, 4096));
    EXPECT_TRUE(readDiagnosticFileTail(directory.path() / "absent.log", 1024).empty());
}

TEST(DiagnosticArchiveTests, RedactedConfigurationMasksPasswordsAndUriCredentials)
{
    Settings settings;
    settings.m_persistence.m_redis_uri = "redis://:redisPass@theater:6379/0";
    settings.m_otlp.m_password = "collectorPass";
    settings.m_cluster.m_database_uri = "postgresql://xmq:pgPass@theater/xmq";
    settings.m_alerts.m_enabled = true;
    CAlertRule rule;
    rule.m_name = "cpu-high";
    rule.m_metric = "cpu_percent_total";
    rule.m_condition = "above";
    rule.m_threshold = 80.0;
    rule.m_duration_seconds = 5;
    settings.m_alerts.m_rules.push_back(rule);

    const auto json = settings.redactedConfigurationJson();
    EXPECT_EQ(string::npos, json.find("redisPass")) << json;
    EXPECT_EQ(string::npos, json.find("collectorPass")) << json;
    EXPECT_EQ(string::npos, json.find("pgPass")) << json;
    EXPECT_NE(string::npos, json.find("*****")) << json;
    EXPECT_NE(string::npos, json.find("\"uri\"")) << json;
    EXPECT_NE(string::npos, json.find("\"database_uri\"")) << json;
    EXPECT_NE(string::npos, json.find("\"password\"")) << json;
    EXPECT_NE(string::npos, json.find("\"alerts\"")) << json;
    EXPECT_NE(string::npos, json.find("\"cpu-high\"")) << json;
}
