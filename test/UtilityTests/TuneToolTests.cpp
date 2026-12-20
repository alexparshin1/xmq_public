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

#include "utilities/TuneTool.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <optional>
#include <string>

using namespace std;
using namespace xmq;

namespace fs = std::filesystem;

namespace {

/// A fake Linux host tree: proc/sys, sysfs, limits, udev and systemd files under a temp root.
class FakeHost
{
public:
    FakeHost()
    {
        const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
        m_root = fs::temp_directory_path() / ("xmq-tune-tests-" + string(info->name()));
        fs::remove_all(m_root);

        m_paths.procSys = m_root / "proc/sys";
        m_paths.sysfsNet = m_root / "sys/class/net";
        m_paths.cpuOnline = m_root / "sys/devices/system/cpu/online";
        m_paths.sysctlDir = m_root / "etc/sysctl.d";
        m_paths.limitsFile = m_root / "etc/security/limits.conf";
        m_paths.limitsDir = m_root / "etc/security/limits.d";
        m_paths.udevDir = m_root / "etc/udev/rules.d";
        m_paths.systemdConfigDir = m_root / "etc/systemd/system";
        m_paths.systemdUnitDirs = {m_root / "etc/systemd/system", m_root / "usr/lib/systemd/system"};

        write(m_paths.procSys / "net/core/somaxconn", "4096\n");
        write(m_paths.procSys / "net/ipv4/tcp_max_syn_backlog", "512\n");
        write(m_paths.procSys / "net/ipv4/tcp_tw_reuse", "2\n");
        write(m_paths.procSys / "net/core/rps_sock_flow_entries", "0\n");

        fs::create_directories(m_paths.sysfsNet / "enp0s3/device");
        write(m_paths.sysfsNet / "enp0s3/operstate", "up\n");
        write(m_paths.sysfsNet / "enp0s3/queues/rx-0/rps_cpus", "0\n");
        write(m_paths.sysfsNet / "enp0s3/queues/rx-0/rps_flow_cnt", "0\n");

        write(m_paths.cpuOnline, "0-3\n");
        write(m_paths.systemdConfigDir / "xmq_server.service", "[Service]\nLimitNOFILE=2097152\n");

        m_options.paths = m_paths;
        m_options.userName = "alice";
        m_options.sessionHardNofile = 524288;
    }

    FakeHost(const FakeHost&) = delete;
    FakeHost& operator=(const FakeHost&) = delete;

    ~FakeHost()
    {
        error_code error;
        fs::remove_all(m_root, error);
    }

    static void write(const fs::path& path, const string& content)
    {
        fs::create_directories(path.parent_path());
        ofstream output(path, ios::binary | ios::trunc);
        output << content;
    }

    static string read(const fs::path& path)
    {
        ifstream input(path, ios::binary);
        return {istreambuf_iterator<char>(input), istreambuf_iterator<char>()};
    }

    const TunePaths& paths() const { return m_paths; }
    TuneOptions& options() { return m_options; }

private:
    fs::path    m_root;
    TunePaths   m_paths;
    TuneOptions m_options;
};

string trimCopy(string text)
{
    const auto begin = text.find_first_not_of(" \t\r\n");
    if (begin == string::npos)
    {
        return {};
    }
    const auto end = text.find_last_not_of(" \t\r\n");
    return text.substr(begin, end - begin + 1);
}

const TuneItem* findItem(const TuneReport& report, const string& name)
{
    for (const auto& item: report.items)
    {
        if (item.name == name)
        {
            return &item;
        }
    }
    return nullptr;
}

} // namespace

TEST(TuneToolTests, freshHostReportsAllDrift)
{
    FakeHost host;
    const auto report = checkTune(host.options());

    EXPECT_TRUE(report.hasDrift());
    EXPECT_FALSE(report.hasErrors());

    const auto* somax = findItem(report, "net.core.somaxconn");
    ASSERT_NE(nullptr, somax);
    EXPECT_EQ(TuneStatus::Drift, somax->status);
    EXPECT_EQ("4096", somax->current);
    EXPECT_EQ(">= 32768", somax->needed);

    const auto* syn = findItem(report, "net.ipv4.tcp_max_syn_backlog");
    ASSERT_NE(nullptr, syn);
    EXPECT_EQ(TuneStatus::Drift, syn->status);
    EXPECT_EQ("512", syn->current);

    const auto* twReuse = findItem(report, "net.ipv4.tcp_tw_reuse");
    ASSERT_NE(nullptr, twReuse);
    EXPECT_EQ(TuneStatus::Drift, twReuse->status);
    EXPECT_EQ("2", twReuse->current);

    const auto* rps = findItem(report, "RPS enp0s3 rx-0");
    ASSERT_NE(nullptr, rps);
    EXPECT_EQ(TuneStatus::Drift, rps->status);
    EXPECT_NE(string::npos, rps->needed.find("rps_cpus=f"));

    const auto* udev = findItem(report, "udev RPS enp0s3");
    ASSERT_NE(nullptr, udev);
    EXPECT_EQ(TuneStatus::Drift, udev->status);

    const auto* limits = findItem(report, "limits.d hard nofile");
    ASSERT_NE(nullptr, limits);
    EXPECT_EQ(TuneStatus::Drift, limits->status);
    EXPECT_EQ("unset", limits->current);

    const auto* session = findItem(report, "current session hard nofile");
    ASSERT_NE(nullptr, session);
    EXPECT_EQ(TuneStatus::Drift, session->status);
    EXPECT_EQ("524288", session->current);

    const auto* service = findItem(report, "xmq_server.service LimitNOFILE");
    ASSERT_NE(nullptr, service);
    EXPECT_EQ(TuneStatus::Ok, service->status);
    EXPECT_EQ("2097152", service->current);

    const auto formatted = formatTuneReport(report);
    EXPECT_NE(string::npos, formatted.find("DRIFT"));
    EXPECT_NE(string::npos, formatted.find("net.core.somaxconn"));
}

TEST(TuneToolTests, dryRunListsChangesAndTouchesNothing)
{
    FakeHost host;
    const auto result = applyTune(host.options(), true);

    EXPECT_TRUE(result.ok());
    EXPECT_FALSE(result.changes.empty());
    EXPECT_TRUE(result.needRelogin);
    EXPECT_FALSE(result.needServiceReload);

    EXPECT_EQ("4096\n", FakeHost::read(host.paths().procSys / "net/core/somaxconn"));
    EXPECT_EQ("0\n", FakeHost::read(host.paths().sysfsNet / "enp0s3/queues/rx-0/rps_cpus"));
    EXPECT_FALSE(fs::exists(host.paths().sysctlDir / "99-xmq-tune.conf"));
    EXPECT_FALSE(fs::exists(host.paths().limitsDir / "99-xmq-tune.conf"));
    EXPECT_FALSE(fs::exists(host.paths().udevDir / "99-xmq-tune.rps.rules"));
}

TEST(TuneToolTests, applyWritesRuntimeAndPersistentSettings)
{
    FakeHost host;
    const auto result = applyTune(host.options(), false);
    ASSERT_TRUE(result.ok()) << (result.errors.empty() ? "" : result.errors.front());

    EXPECT_NE(string::npos, FakeHost::read(host.paths().procSys / "net/core/somaxconn").find("32768"));
    EXPECT_NE(string::npos, FakeHost::read(host.paths().procSys / "net/ipv4/tcp_max_syn_backlog").find("16384"));
    EXPECT_NE(string::npos, FakeHost::read(host.paths().procSys / "net/ipv4/tcp_tw_reuse").find("1"));
    EXPECT_NE(string::npos, FakeHost::read(host.paths().procSys / "net/core/rps_sock_flow_entries").find("32768"));
    EXPECT_EQ("f", trimCopy(FakeHost::read(host.paths().sysfsNet / "enp0s3/queues/rx-0/rps_cpus")));
    EXPECT_EQ("32768", trimCopy(FakeHost::read(host.paths().sysfsNet / "enp0s3/queues/rx-0/rps_flow_cnt")));

    const auto sysctl = FakeHost::read(host.paths().sysctlDir / "99-xmq-tune.conf");
    EXPECT_NE(string::npos, sysctl.find("# Managed by xmq_tune"));
    EXPECT_NE(string::npos, sysctl.find("net.core.somaxconn = 32768"));
    EXPECT_NE(string::npos, sysctl.find("net.ipv4.tcp_max_syn_backlog = 16384"));
    EXPECT_NE(string::npos, sysctl.find("net.ipv4.tcp_tw_reuse = 1"));
    EXPECT_NE(string::npos, sysctl.find("net.core.rps_sock_flow_entries = 32768"));

    const auto limits = FakeHost::read(host.paths().limitsDir / "99-xmq-tune.conf");
    EXPECT_NE(string::npos, limits.find("* soft nofile 2000000"));
    EXPECT_NE(string::npos, limits.find("* hard nofile 2000000"));

    const auto udev = FakeHost::read(host.paths().udevDir / "99-xmq-tune.rps.rules");
    EXPECT_NE(string::npos, udev.find("KERNEL==\"enp0s3\""));
    EXPECT_NE(string::npos, udev.find("rps_cpus}=\"f\""));
    EXPECT_NE(string::npos, udev.find("rps_flow_cnt}=\"32768\""));
    EXPECT_TRUE(result.needRelogin);
    EXPECT_FALSE(result.needServiceReload);

    host.options().sessionHardNofile = 2000000;
    const auto report = checkTune(host.options());
    EXPECT_FALSE(report.hasDrift());
    EXPECT_FALSE(report.hasErrors());
}

TEST(TuneToolTests, applyKeepsValuesAlreadyAboveTheFloor)
{
    FakeHost host;
    FakeHost::write(host.paths().procSys / "net/core/somaxconn", "65535\n");
    FakeHost::write(host.paths().procSys / "net/ipv4/tcp_max_syn_backlog", "70000\n");

    const auto result = applyTune(host.options(), false);
    ASSERT_TRUE(result.ok());
    const auto sysctl = FakeHost::read(host.paths().sysctlDir / "99-xmq-tune.conf");
    EXPECT_NE(string::npos, sysctl.find("net.core.somaxconn = 65535"));
    EXPECT_NE(string::npos, sysctl.find("net.ipv4.tcp_max_syn_backlog = 70000"));
    EXPECT_EQ("65535\n", FakeHost::read(host.paths().procSys / "net/core/somaxconn"));
    EXPECT_EQ("70000\n", FakeHost::read(host.paths().procSys / "net/ipv4/tcp_max_syn_backlog"));
    for (const auto& change: result.changes)
    {
        EXPECT_EQ(string::npos, change.find("net.core.somaxconn"));
    }
}

TEST(TuneToolTests, applyAddsServiceDropInForLowUnitLimit)
{
    FakeHost host;
    FakeHost::write(host.paths().systemdConfigDir / "xmq_server.service", "[Service]\nLimitNOFILE=524288\n");

    const auto reportBefore = checkTune(host.options());
    const auto* serviceBefore = findItem(reportBefore, "xmq_server.service LimitNOFILE");
    ASSERT_NE(nullptr, serviceBefore);
    EXPECT_EQ(TuneStatus::Drift, serviceBefore->status);

    const auto result = applyTune(host.options(), false);
    ASSERT_TRUE(result.ok());
    EXPECT_TRUE(result.needServiceReload);
    const auto dropIn = host.paths().systemdConfigDir / "xmq_server.service.d/99-xmq-tune.conf";
    ASSERT_TRUE(fs::exists(dropIn));
    EXPECT_NE(string::npos, FakeHost::read(dropIn).find("LimitNOFILE=2097152"));

    host.options().sessionHardNofile = 2000000;
    const auto reportAfter = checkTune(host.options());
    EXPECT_FALSE(reportAfter.hasDrift());
}

TEST(TuneToolTests, refusesToOverwriteUnmanagedFile)
{
    FakeHost host;
    const auto path = host.paths().sysctlDir / "99-xmq-tune.conf";
    FakeHost::write(path, "# operator settings\nnet.core.somaxconn = 1000\n");

    const auto result = applyTune(host.options(), true);
    EXPECT_FALSE(result.ok());
    ASSERT_FALSE(result.errors.empty());
    EXPECT_NE(string::npos, result.errors.front().find(path.string()));
    EXPECT_NE(string::npos, result.errors.front().find("not managed by xmq_tune"));
}

TEST(TuneToolTests, explicitInterfaceWithSeveralQueuesIsSkipped)
{
    FakeHost host;
    fs::create_directories(host.paths().sysfsNet / "eth0/device");
    FakeHost::write(host.paths().sysfsNet / "eth0/operstate", "up\n");
    FakeHost::write(host.paths().sysfsNet / "eth0/queues/rx-0/rps_cpus", "0\n");
    FakeHost::write(host.paths().sysfsNet / "eth0/queues/rx-1/rps_cpus", "0\n");
    host.options().interfaceName = "eth0";

    const auto report = checkTune(host.options());
    const auto* item = findItem(report, "RPS eth0");
    ASSERT_NE(nullptr, item);
    EXPECT_EQ(TuneStatus::Skipped, item->status);
    EXPECT_EQ("2 receive queues", item->current);
}
