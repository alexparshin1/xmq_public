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

#pragma once

#include "ServerTests/ServerTests.h"
#include "server/ControlService.h"
#include "server/ControlServiceListener.h"
#include "server/ServerController.h"

namespace xmq {

/**
 * @brief Controller standing in for the real one, around a server the fixture already started.
 *
 * ControlService reaches the server through a controller rather than holding one directly, so
 * that a stopped server leaves the interface intact. The tests need the same shape without
 * taking over the fixture's server lifecycle, so starting and stopping here only move the flag
 * the service reads.
 */
class XMQ_EXPORT TestServerController final : public IServerController
{
public:
    TestServerController(Server* server, std::shared_ptr<Settings> settings)
        : m_server(server)
        , m_settings(std::move(settings))
    {
    }

    [[nodiscard]] const std::shared_ptr<sptk::LogEngine>& getLogEngine() const override { return m_logEngine; }
    [[nodiscard]] sptk::String getServiceName() const override { return "XMQ Test Service"; }
    [[nodiscard]] sptk::String getServiceDescription() const override { return "XMQ Test Service"; }

    void startService() override {}
    void stopService() override {}
    void pauseMqtt() override { m_mqttPaused = true; }
    void resumeMqtt() override { m_mqttPaused = false; }
    [[nodiscard]] bool isMqttPaused() const override { return m_mqttPaused; }
    [[nodiscard]] int  reloads() const { return m_reloads; }
    [[nodiscard]] int  restores() const { return m_restores; }
    bool reloadConfiguration(std::string&) override { ++m_reloads; return true; }
    void restoreBackup(std::string_view, const std::string&, std::string& message) override
    {
        ++m_restores;
        message = "Backup restored.";
    }
    bool isStopped(std::chrono::milliseconds) override { return m_server == nullptr; }

    bool startServing(std::string&, std::optional<bool> cleanState = std::nullopt) override
    {
        m_serving = true;
        m_cleanStateOnStart = cleanState;
        return true;
    }

    /// The real one reads the configuration from disk; these tests are about the control service,
    /// not about what is on disk beside it.
    ExtensionHost::Report reloadExtensions() override
    {
        return {};
    }

    /// The real one reads the accounts from the store; this double has no store, and no test here
    /// asks it to - only that SIGHUP's handling can reach the interface.
    std::string reloadAccounts() override
    {
        return "Accounts re-read from the test double.";
    }

    /// The real one rotates the log engine's file; this double has no log engine of its own to
    /// rotate, and no test here asks it to - only that SIGHUP's handling can reach the interface.
    std::filesystem::path rotateLog() override
    {
        return {};
    }

    /// These tests are about the control service, not about which extensions a broker happens to
    /// have loaded - and this double has no broker behind it to ask.
    std::vector<ExtensionHost::Description> describeExtensions() override
    {
        return {};
    }

    ExtensionHost::Report switchExtension(const std::string& name, bool) override
    {
        return ExtensionHost::Report::note(name + ": no broker behind this controller");
    }

    ExtensionHost::Report addExtensionInstance(const std::string& name, const std::string& instance,
                                               const std::string& displayName) override
    {
        return ExtensionHost::Report::note(displayName + " (" + name + "/" + instance + "): no broker behind this controller");
    }

    ExtensionHost::Report renameExtensionInstance(const std::string& name, const std::string& instance,
                                                 const std::string& displayName) override
    {
        return ExtensionHost::Report::note(name + "/" + instance + ": renamed to " + displayName);
    }

    ExtensionHost::Report removeExtensionInstance(const std::string& name, const std::string& instance) override
    {
        return ExtensionHost::Report::note(name + "/" + instance + ": removed");
    }

    ExtensionHost::Report switchExtensionEnabled(const std::string& name, bool on) override
    {
        return ExtensionHost::Report::note(name + (on ? ": enabled" : ": disabled"));
    }

    ExtensionHost::Report setConfigurationEnabled(const std::string& identity, bool on) override
    {
        return ExtensionHost::Report::note(identity + (on ? ": configuration enabled" : ": configuration disabled"));
    }

    ExtensionHost::Report setExtensionSettings(const std::string& name,
                                               const std::map<std::string, std::string>&) override
    {
        return ExtensionHost::Report::note(name + ": no broker behind this controller");
    }

    void stopServing(std::optional<bool> cleanState = std::nullopt) override
    {
        m_serving = false;
        m_cleanStateOnStop = cleanState;
    }
    /// This double has no Prometheus endpoint of its own; the tests that need one use the real
    /// controller. The flag is kept so a control-service test can see what was asked for.
    bool applyPrometheusSettings(std::string&) override
    {
        m_prometheusListening = m_settings && !m_settings->m_prometheus.isNull() &&
                                m_settings->m_prometheus.m_enabled.asBool();
        return true;
    }

    [[nodiscard]] bool prometheusListening() const override { return m_prometheusListening; }

    /// This double has no OTLP exporter of its own; the tests that need one use the real
    /// controller. The flag is kept so a control-service test can see what was asked for.
    void applyOtlpSettings(std::string& reason) override
    {
        m_otlpActive = m_settings && !m_settings->m_otlp.isNull() &&
                       m_settings->m_otlp.m_enabled.asBool() &&
                       !m_settings->m_otlp.m_endpoint.asString().empty();
        if (m_settings && !m_settings->m_otlp.isNull() &&
            m_settings->m_otlp.m_enabled.asBool() && !m_otlpActive)
        {
            reason = "otlp.enabled is set without an endpoint.";
        }
    }

    [[nodiscard]] bool otlpActive() const override { return m_otlpActive; }

    /// This double has no history sampler of its own; the tests that need one use the real
    /// controller. The flag is kept so a control-service test can see what was asked for.
    void applyHistorySettings(std::string&) override
    {
        m_historyActive = m_settings && !m_settings->m_history.isNull() &&
                          m_settings->m_history.m_enabled.asBool();
    }

    [[nodiscard]] bool historyActive() const override { return m_historyActive; }

    /// This double has no alert engine of its own; the flag is kept so a control-service test
    /// can see what was asked for.
    void applyAlertsSettings() override
    {
        m_alertsActive = m_settings && !m_settings->m_alerts.isNull() &&
                         m_settings->m_alerts.m_enabled.asBool() &&
                         m_settings->m_alerts.m_rules.size() > 0;
    }

    [[nodiscard]] bool alertsActive() const override { return m_alertsActive; }

    [[nodiscard]] std::vector<AlertStateView> alertStates() const override { return m_alertStates; }

    [[nodiscard]] std::shared_ptr<TraceManager> traceManager() const override { return m_trace; }

    /// Makes the double answer trace operations with this manager.
    void setTraceManager(std::shared_ptr<TraceManager> trace) { m_trace = std::move(trace); }

    [[nodiscard]] std::string createDiagnosticArchive(std::string& fileName) override
    {
        fileName = m_diagnosticFileName;
        return m_diagnosticArchive;
    }

    /// Makes the double answer GetDiagnosticArchive with this ZIP payload and file name.
    void setDiagnosticArchive(std::string content, std::string fileName)
    {
        m_diagnosticArchive = std::move(content);
        m_diagnosticFileName = std::move(fileName);
    }

    [[nodiscard]] std::string createBackupArchive(std::string& fileName) override
    {
        fileName = m_backupFileName;
        return m_backupArchive;
    }

    [[nodiscard]] std::string createTemplateArchive(std::string& fileName) override
    {
        fileName = m_templateFileName;
        return m_templateArchive;
    }

    /// Makes the double answer GetBackupArchive with this ZIP payload and file name.
    void setBackupArchive(std::string content, std::string fileName)
    {
        m_backupArchive = std::move(content);
        m_backupFileName = std::move(fileName);
    }

    /// Makes the double answer GetTemplateArchive with this ZIP payload and file name.
    void setTemplateArchive(std::string content, std::string fileName)
    {
        m_templateArchive = std::move(content);
        m_templateFileName = std::move(fileName);
    }

    /// Makes the double answer GetAlerts with these rule states.
    void setAlertStates(std::vector<AlertStateView> states) { m_alertStates = std::move(states); }

    [[nodiscard]] bool isServing() const override { return m_serving && m_server != nullptr; }

    /// What the last start and stop were asked to do with the stored state, for the tests that ask.
    [[nodiscard]] std::optional<bool> cleanStateOnStart() const { return m_cleanStateOnStart; }
    [[nodiscard]] std::optional<bool> cleanStateOnStop() const { return m_cleanStateOnStop; }
    void                              forgetCleanState()
    {
        m_cleanStateOnStart.reset();
        m_cleanStateOnStop.reset();
    }

    // The fixture serves no interface, so there is nothing to move; the port is recorded instead,
    // so a test can see what was asked for.
    bool moveControlService(uint16_t port, std::string&) override
    {
        m_controlServicePort = port;
        return true;
    }

    [[nodiscard]] uint16_t controlServicePort() const { return m_controlServicePort; }

    // The interface a test serves, when it serves one at all. Set by the fixture that starts a
    // listener, so that installing a certificate reaches it the way it reaches the real one.
    void setControlServiceListener(SControlServiceListener listener)
    {
        m_controlServiceListener = std::move(listener);
    }

    bool updateControlServiceKeys(const std::filesystem::path& certificateFile,
                                  const std::filesystem::path& privateKeyFile,
                                  std::string&                 reason) override
    {
        if (!m_controlServiceListener)
        {
            reason = "The configuration interface is not running.";
            return false;
        }

        try
        {
            m_controlServiceListener->useKeys(std::make_shared<sptk::SSLKeys>(privateKeyFile, certificateFile));
            return true;
        }
        catch (const sptk::Exception& exception)
        {
            reason = exception.what();
            return false;
        }
    }

    bool setControlServiceEncrypted(const bool encrypted, std::string& reason) override
    {
        if (!m_controlServiceListener)
        {
            reason = "The configuration interface is not running.";
            return false;
        }

        try
        {
            // The keys the fixture built the listener with, rather than a certificate prepared
            // from settings: a test must not write into the machine's certificates directory just
            // by turning encryption back on.
            m_controlServiceListener->serveEncrypted(encrypted ? m_webServiceKeys : nullptr);
            return true;
        }
        catch (const sptk::Exception& exception)
        {
            reason = exception.what();
            return false;
        }
    }

    void setWebServiceKeys(std::shared_ptr<sptk::SSLKeys> sslKeys) { m_webServiceKeys = std::move(sslKeys); }

    bool setControlServiceWhitelist(const std::string& whitelist, std::string& reason) override
    {
        if (!m_controlServiceListener)
        {
            reason = "The configuration interface is not running.";
            return false;
        }

        try
        {
            m_controlServiceListener->setWhitelist(whitelist);
            m_webServiceWhitelist = whitelist;
            return true;
        }
        catch (const std::exception& exception)
        {
            reason = exception.what();
            return false;
        }
    }

    [[nodiscard]] const std::string& webServiceWhitelist() const { return m_webServiceWhitelist; }

    [[nodiscard]] Server* getServer() const override { return m_serving ? m_server : nullptr; }

    /// These tests are about the control service, not about the counters behind it: the real
    /// controller reads them under the lock it holds over the running server, and a double that
    /// answered with figures no broker produced would only be believed by a test that wanted them.
    [[nodiscard]] std::optional<BrokerMetrics> brokerMetrics() const override { return std::nullopt; }

    [[nodiscard]] const std::shared_ptr<Settings>& getSettings() const override { return m_settings; }

private:
    Server*                          m_server;
    std::shared_ptr<Settings>        m_settings;
    std::shared_ptr<sptk::LogEngine> m_logEngine;
    bool                             m_serving {true};
    bool                             m_mqttPaused {false};
    int                              m_reloads {0};
    int                              m_restores {0};
    /// What the last start and stop were asked to do with the stored state. Empty when the caller
    /// said nothing, which is every caller except the dashboard's start and stop windows.
    std::optional<bool>              m_cleanStateOnStart;
    std::optional<bool>              m_cleanStateOnStop;
    uint16_t                         m_controlServicePort {0};
    bool                             m_prometheusListening {false};
    bool                             m_otlpActive {false};
    bool                             m_historyActive {false};
    bool                             m_alertsActive {false};
    std::vector<AlertStateView>      m_alertStates;
    std::shared_ptr<TraceManager>    m_trace;
    std::string                      m_diagnosticArchive;
    std::string                      m_diagnosticFileName {"diagnostics-test.zip"};
    std::string                      m_backupArchive;
    std::string                      m_backupFileName {"backup-test.zip"};
    std::string                      m_templateArchive;
    std::string                      m_templateFileName {"template-test.zip"};
    SControlServiceListener          m_controlServiceListener;
    std::shared_ptr<sptk::SSLKeys>   m_webServiceKeys;
    std::string                      m_webServiceWhitelist;
};

class XMQ_EXPORT XMQ_ControlServiceTests : public XMQ_ServerTests
{
protected:
    void        SetUp() override;
    void        TearDown() override;
    std::string Login(const std::string& username, const std::string& password) const;

    std::shared_ptr<TestServerController> m_controller;
    std::shared_ptr<ControlService>       m_controlService;
};

} // namespace xmq
