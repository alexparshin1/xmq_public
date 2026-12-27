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

#include "Server.h"
#include "PrometheusExporter.h"
#include "OtlpExporter.h"
#include "MetricsHistory.h"
#include "AlertEngine.h"
#include "TraceManager.h"

#include <sptk5/cutils>

#include <thread>
#include <vector>

namespace xmq {
/**
 * Server that is controlled by OSService.
 */
class XMQ_EXPORT IServerController
{
public:
    virtual ~IServerController() = default;

    /**
     * @return Server's log engine.
     */
    [[nodiscard]] virtual const std::shared_ptr<sptk::LogEngine>& getLogEngine() const = 0;

    /**
     * @return Service name.
     */
    [[nodiscard]] virtual sptk::String getServiceName() const = 0;

    /**
     * @return Service name.
     */
    [[nodiscard]] virtual sptk::String getServiceDescription() const = 0;

    /**
     * @brief Start server execution.
     */
    virtual void startService() = 0;

    /**
     * Stop server execution.
     */
    virtual void stopService() = 0;

    /// Stop serving MQTT clients while keeping the process and the configuration interface alive.
    virtual void pauseMqtt() = 0;
    /// Resume MQTT service after pauseMqtt().
    virtual void resumeMqtt() = 0;
    [[nodiscard]] virtual bool isMqttPaused() const = 0;

    /// Re-read the configuration file/database and recreate the MQTT server with it.
    /// @param reason Receives why the reload failed.
    /// @return True when the configuration was loaded and the server recreated (or stayed stopped).
    virtual bool reloadConfiguration(std::string& reason) = 0;

    /// Restore a backup archive into this node: hard-overwrite configuration, and handle stored
    /// data according to dataMode ("preserve", "restore" or "clear"). Stops and restarts serving.
    virtual void restoreBackup(std::string_view archiveBytes, const std::string& dataMode,
                               std::string& message) = 0;

    /**
     * @brief Wait until server is stopped or timeout occurs.
     * @param sleepInterval     Sleep interval.
     * @return True if the server was stopped.
     */
    virtual bool isStopped(std::chrono::milliseconds sleepInterval) = 0;

    /**
     * @brief Start serving MQTT, if it is not being served already.
     *
     * Distinct from startService(), which is the process lifetime: this brings up an MQTT server
     * within a process that is already running, and leaves the configuration interface untouched.
     *
     * @param reason        Receives why the server could not be started, when it could not.
     * @return true if MQTT is being served when this returns.
     */
    /**
     * @brief Re-read the extension configuration on a running broker.
     *
     * @return One line per extension that was affected. Empty when nothing had changed, which is
     *         itself worth saying back: an operator who edited the wrong file needs to know that
     *         the broker found nothing to do.
     */
    virtual ExtensionHost::Report reloadExtensions() = 0;

    /**
     * @brief Re-read the accounts on a running broker, from the store it reads them from.
     *
     * What SIGHUP does for accounts. The broker holds every account and its verifier in memory,
     * because the password check runs on the CONNECT path, so a change written by another node or
     * by `xmq_passwd` while the broker runs is invisible until this is called or the process
     * restarts.
     *
     * @return One line saying where the accounts were read from.
     * @throws sptk::Exception when they cannot be read; the ones in memory stay.
     */
    virtual std::string reloadAccounts() = 0;

    /**
     * @brief Set the log aside and start a fresh one, the way the daily rotation does.
     *
     * The same operation SIGHUP conventionally asks a daemon to do, on demand rather than at
     * midnight - useful to logrotate, or to anyone who wants the current log's tail to mean
     * "since I asked" rather than "since midnight".
     *
     * @return path of the archived (previous) log, or empty when there was nothing to archive.
     */
    virtual std::filesystem::path rotateLog() = 0;

    /// What the interface shows on the Extensions screen. Empty while the MQTT server is stopped:
    /// extensions live inside it, so there is nothing loaded to describe.
    virtual std::vector<ExtensionHost::Description> describeExtensions() = 0;

    /// Switches one on or off on a running broker. Enable also starts it, disable also stops it.
    virtual ExtensionHost::Report switchExtension(const std::string& name, bool on) = 0;

    /// Adds one more settings set of an extension, writing a new configuration fragment for it.
    virtual ExtensionHost::Report addExtensionInstance(const std::string& name, const std::string& instance,
                                                        const std::string& displayName) = 0;
    virtual ExtensionHost::Report renameExtensionInstance(const std::string& name, const std::string& instance,
                                                          const std::string& displayName) = 0;
    virtual ExtensionHost::Report removeExtensionInstance(const std::string& name, const std::string& instance) = 0;
    virtual ExtensionHost::Report switchExtensionEnabled(const std::string& name, bool on) = 0;
    virtual ExtensionHost::Report setConfigurationEnabled(const std::string& identity, bool on) = 0;

    /// Writes an extension's settings back to the file its entry came from, then applies them
    /// without stopping the broker. Written first: a value that cannot be written is never applied.
    virtual ExtensionHost::Report setExtensionSettings(const std::string&                        name,
                                               const std::map<std::string, std::string>& settings) = 0;

    /**
     * @param cleanStart  Whether this start discards the node's stored state, when the caller has
     *                    decided for this start alone - the dashboard asks before a restart and
     *                    sends the answer with it. Empty leaves it to persistence.clean_start.
     */
    virtual bool startServing(std::string& reason, std::optional<bool> cleanStart = std::nullopt) = 0;

    /**
     * @brief Stop serving MQTT, keeping the process and the configuration interface alive.
     *
     * The server object is destroyed rather than quiesced, so its listeners, sessions, bridges,
     * delivery threads and storage connections all go with it.
     */
    /**
     * @param cleanState  Whether stopping also drops this node's stored state, when the caller has
     *                    decided that - the dashboard asks before a stop. Empty leaves the state.
     */
    virtual void stopServing(std::optional<bool> cleanState = std::nullopt) = 0;

    /**
     * @return true if an MQTT server is currently running.
     */
    [[nodiscard]] virtual bool isServing() const = 0;

    /**
     * @brief Serve the configuration interface on another port, without restarting the process.
     *
     * So that a page which has just changed the interface port can send the browser to the new
     * one, rather than telling someone to restart the service and find their way back by hand.
     *
     * The address is decided here rather than passed in: it follows whether the administrator
     * has a password yet, so a setup that has just set one moves the interface off the loopback
     * address by calling this with the port it is already on.
     *
     * @param port          Port to serve the interface on.
     * @param reason        Receives why the interface could not move, when it could not.
     * @return true if the interface is now served on that port.
     */
    virtual bool moveControlService(uint16_t port, std::string& reason) = 0;

    /**
     * @brief Serve the configuration interface with a newly installed certificate.
     *
     * So that replacing the certificate does not require a restart, and does not disconnect the
     * session that replaced it. Connections already open keep the previous certificate.
     *
     * @param certificateFile   Certificate to serve.
     * @param privateKeyFile    Its private key.
     * @param reason            Receives why the interface kept the old certificate, when it did.
     * @return true if the interface is now serving the new certificate.
     */
    virtual bool updateControlServiceKeys(const std::filesystem::path& certificateFile,
                                          const std::filesystem::path& privateKeyFile,
                                          std::string&                 reason) = 0;

    /**
     * @brief Serve the configuration interface over the other scheme, without restarting.
     *
     * Turning encryption on prepares a certificate the same way starting up does, so an interface
     * that has never been encrypted does not need one installed first.
     *
     * @param encrypted     True to serve HTTPS, false to serve plain HTTP.
     * @param reason        Receives why the scheme did not change, when it did not.
     * @return true if the interface is now served over the requested scheme.
     */
    virtual bool setControlServiceEncrypted(bool encrypted, std::string& reason) = 0;

    /**
     * @brief Replace the interface's IP allow list, taking effect at the next accept.
     *
     * @param whitelist  Comma-separated IPv4 addresses with optional prefixes; empty means anyone.
     * @param reason     Receives why the list did not change, when it did not.
     * @return true if the interface now uses the new list.
     */
    virtual bool setControlServiceWhitelist(const std::string& whitelist, std::string& reason) = 0;

    /**
     * @brief Apply the Prometheus endpoint settings now in force.
     *
     * Stops the endpoint if it is running and starts it again from the configuration, which is
     * how a port or address change takes effect without restarting the broker. Called after the
     * interface has written the section, and again on a start.
     *
     * @param reason        Receives why the endpoint is not listening, when it is not.
     * @return true when the endpoint is in the state the configuration asks for.
     */
    virtual bool applyPrometheusSettings(std::string& reason) = 0;

    /**
     * @return true while the Prometheus endpoint is listening.
     */
    [[nodiscard]] virtual bool prometheusListening() const = 0;

    /**
     * @brief Apply the OpenTelemetry export settings now in force.
     *
     * Stops the exporter if it is running and starts it again from the configuration, the way
     * the Prometheus endpoint takes a new port. Called after the interface has written the
     * section, and again on a start.
     *
     * @param reason        Receives why the export is not running, when it should be.
     */
    virtual void applyOtlpSettings(std::string& reason) = 0;

    /**
     * @return true while the exporter is configured and its thread is running.
     */
    [[nodiscard]] virtual bool otlpActive() const = 0;

    /**
     * @brief Apply the metric history settings now in force.
     *
     * Stops the sampler if it is running and starts it again from the configuration, the way
     * the OTLP export takes a new endpoint. Called after the interface has written the
     * section, and again on a start.
     *
     * @param reason        Receives why the history is not recorded, when it should be.
     */
    virtual void applyHistorySettings(std::string& reason) = 0;

    /**
     * @return true while the history is configured and its sampler thread is running.
     */
    [[nodiscard]] virtual bool historyActive() const = 0;

    /**
     * @brief Apply the alert rules now in force.
     *
     * Stops the evaluation thread if it is running and starts it again from the configuration,
     * the way the history takes new settings. Called after the interface has written the
     * section, and again on a start.
     */
    virtual void applyAlertsSettings() = 0;

    /**
     * @return true while the alerts are configured and the evaluation thread is running.
     */
    [[nodiscard]] virtual bool alertsActive() const = 0;

    /**
     * @brief The state of every configured alert rule.
     */
    [[nodiscard]] virtual std::vector<AlertStateView> alertStates() const = 0;

    /**
     * @brief The node's live traffic recordings.
     *
     * Owned by the controller for the lifetime of the process, so a recording list and its
     * files outlive a stop and restart of MQTT.
     */
    [[nodiscard]] virtual std::shared_ptr<TraceManager> traceManager() const = 0;

    /**
     * @brief Build a diagnostic archive as one ZIP and name the file.
     *
     * Redacted configuration, node identity, version, logs, current statistics, cluster
     * membership, extension settings and recent metric history, with secrets masked. Never a
     * copy of a password, private key, token or raw database.
     */
    [[nodiscard]] virtual std::string createDiagnosticArchive(std::string& fileName) = 0;

    /**
     * @brief Build a full backup archive as one ZIP and name the file.
     *
     * Configuration with secrets, TLS material, configuration database logical dump and
     * persistent broker records. Contains secrets and private keys.
     */
    [[nodiscard]] virtual std::string createBackupArchive(std::string& fileName) = 0;

    /**
     * @brief Build a sanitized deployment template archive as one ZIP and name the file.
     *
     * Standalone configuration without secrets, private keys or persistent broker state.
     */
    [[nodiscard]] virtual std::string createTemplateArchive(std::string& fileName) = 0;

    /**
     * @brief The running broker's counters, or nothing while MQTT is stopped.
     *
     * What `xmq_signal statistics` - SIGUSR1 - writes to the log, and what the Prometheus
     * endpoint answers with. Under the controller's lock, so a report cannot name a server that
     * is being destroyed.
     */
    [[nodiscard]] virtual std::optional<BrokerMetrics> brokerMetrics() const = 0;

    /**
     * @return The running server, or nullptr while MQTT is stopped.
     */
    [[nodiscard]] virtual Server* getServer() const = 0;

    /**
     * @return Server settings, which outlive any individual server.
     */
    [[nodiscard]] virtual const std::shared_ptr<Settings>& getSettings() const = 0;
};

/**
 * Server that is controlled by OSService.
 */
class XMQ_EXPORT ServerController final : public IServerController
{
public:
    /**
     * @brief Constructor.
     * @param settings          Server settings.
     */
    explicit ServerController(const std::shared_ptr<Settings>& settings);

    ~ServerController() override;

    /**
     * @return Server's log engine.
     */
    [[nodiscard]] const std::shared_ptr<sptk::LogEngine>& getLogEngine() const override;

    /**
     * @return Service name.
     */
    [[nodiscard]] sptk::String getServiceName() const override;

    /**
     * @return Service description.
     */
    [[nodiscard]] sptk::String getServiceDescription() const override;

    /**
     * Start server execution.
     */
    void startService() override;

    /**
     * Stop server execution.
     */
    void stopService() override;

    /**
     *
     * @param sleepInterval     Sleep interval.
     * @return True if the server was stopped.
     */
    bool isStopped(std::chrono::milliseconds sleepInterval) override;

    ExtensionHost::Report            reloadExtensions() override;
    std::string                      reloadAccounts() override;
    std::filesystem::path            rotateLog() override;
    std::vector<ExtensionHost::Description> describeExtensions() override;
    ExtensionHost::Report            switchExtension(const std::string& name, bool on) override;
    ExtensionHost::Report            addExtensionInstance(const std::string& name, const std::string& instance,
                                                          const std::string& displayName) override;
    ExtensionHost::Report            renameExtensionInstance(const std::string& name, const std::string& instance,
                                                              const std::string& displayName) override;
    ExtensionHost::Report            removeExtensionInstance(const std::string& name, const std::string& instance) override;
    ExtensionHost::Report            switchExtensionEnabled(const std::string& name, bool on) override;
    ExtensionHost::Report            setConfigurationEnabled(const std::string& identity, bool on) override;
    ExtensionHost::Report            setExtensionSettings(
        const std::string& name, const std::map<std::string, std::string>& settings) override;
    bool                             startServing(std::string& reason, std::optional<bool> cleanStart = std::nullopt) override;
    void                             stopServing(std::optional<bool> cleanState = std::nullopt) override;
    [[nodiscard]] bool               isServing() const override;
    void                             pauseMqtt() override;
    void                             resumeMqtt() override;
    [[nodiscard]] bool               isMqttPaused() const override;
    bool                             reloadConfiguration(std::string& reason) override;
    void                             restoreBackup(std::string_view archiveBytes, const std::string& dataMode,
                                                    std::string& message) override;
    bool                             moveControlService(uint16_t port, std::string& reason) override;
    bool                             applyPrometheusSettings(std::string& reason) override;
    [[nodiscard]] bool               prometheusListening() const override;
    void                             applyOtlpSettings(std::string& reason) override;
    [[nodiscard]] bool               otlpActive() const override;
    void                             applyHistorySettings(std::string& reason) override;
    [[nodiscard]] bool               historyActive() const override;
    void                             applyAlertsSettings() override;
    [[nodiscard]] bool               alertsActive() const override;
    [[nodiscard]] std::vector<AlertStateView> alertStates() const override;
    [[nodiscard]] std::shared_ptr<TraceManager> traceManager() const override;
    [[nodiscard]] std::string        createDiagnosticArchive(std::string& fileName) override;
    [[nodiscard]] std::string        createBackupArchive(std::string& fileName) override;
    [[nodiscard]] std::string        createTemplateArchive(std::string& fileName) override;
    bool                             updateControlServiceKeys(const std::filesystem::path& certificateFile,
                                                              const std::filesystem::path& privateKeyFile,
                                                              std::string&                 reason) override;
    bool                             setControlServiceEncrypted(bool encrypted, std::string& reason) override;
    bool                             setControlServiceWhitelist(const std::string& whitelist, std::string& reason) override;
    [[nodiscard]] std::optional<BrokerMetrics> brokerMetrics() const override;
    [[nodiscard]] Server*            getServer() const override;
    [[nodiscard]] const std::shared_ptr<Settings>& getSettings() const override;

    /**
     * @brief The file the log engine will write to, from what the configuration asked for.
     *
     * A configured name with no directory in it is resolved against the logs directory, keeping
     * the name. An absolute or relative path with a directory is taken as given.
     *
     * @param settings          Server settings.
     * @return path of the log file.
     */
    static std::filesystem::path logFilePath(const Settings& settings);

private:
    /// Install the cluster link maintenance callback on a newly created server.
    void installMaintenanceHandler(Server& server);

    /// Execute a maintenance request received from another cluster node.
    cluster::MaintenanceReply handleClusterMaintenance(const std::string& action,
                                                       const std::string& payload);

    /// Whole-cluster restore: pause barrier, hard overwrite shared state, restore every node's
    /// local artefacts, restart and resume.
    void restoreClusterBackup(std::string_view archiveBytes, const std::string& dataMode,
                              std::string& message);

    mutable std::mutex               m_mutex;     ///< Guards the server instance against concurrent start/stop.
    std::mutex                       m_maintenanceMutex; ///< Serialises backup and restore operations.
    std::mutex                       m_maintenanceThreadsMutex;
    std::vector<std::thread>         m_maintenanceThreads; ///< Detached reload workers, joined on teardown.
    std::atomic_bool                 m_mqttPaused {false}; ///< MQTT pause requested.
    std::shared_ptr<Settings>        m_settings;  ///< Server settings.
    std::shared_ptr<OtlpExporter>    m_otlpExporter; ///< The OpenTelemetry export, built before the log engine.
    std::shared_ptr<MetricsHistory>  m_history;   ///< The metric history, built before the log engine.
    std::shared_ptr<AlertEngine>     m_alerts;    ///< The alert rules, built before the log engine.
    std::shared_ptr<TraceManager>    m_trace;     ///< Live traffic recordings, for the process lifetime.
    std::shared_ptr<sptk::LogEngine> m_logEngine; ///< Server log engine.

    /**
     * @brief Fires the daily log rotation.
     *
     * Its own timer rather than the server's: the log exists whether or not the broker managed to
     * start serving, and a server that failed to start is exactly the one whose log matters.
     */
    sptk::Timer       m_logRotationTimer;
    sptk::STimerEvent m_logRotationEvent; ///< The next rotation, kept so that it can be cancelled.

    /**
     * @brief Arranges for the log to be set aside at the next midnight, and again every midnight.
     *
     * Each firing schedules the one after it rather than repeating on a 24-hour interval, so the
     * rotation stays on midnight instead of drifting to whatever time the server happened to start,
     * and follows the clock through a change of daylight saving.
     */
    void scheduleLogRotation();

    /**
     * @brief How many rotated logs the configuration asks to keep.
     * @return the number, or LogEngine::keepAllArchives when none are to be deleted.
     */
    [[nodiscard]] size_t logsToKeep() const;
    std::unique_ptr<Server>          m_xmqServer; ///< Server instance, absent while MQTT is stopped.

    /**
     * @brief Configuration interface listener.
     *
     * Owned here rather than by the server, so that stopping MQTT can destroy the server outright
     * while the interface carries on. It is what the user is pressing Start in, so it must outlive
     * every server it starts - including one that fails to start at all.
     */
    SControlServiceListener m_controlServiceListener;

    /**
     * @brief Prometheus scrape endpoint.
     *
     * Owned here for the same reason as the interface: it must outlive every server it
     * describes, so a stopped broker still answers with xmq_up 0 rather than with nothing.
     * Absent when the configuration does not enable it.
     */
    std::unique_ptr<PrometheusExporter> m_prometheusExporter;
    mutable std::mutex                  m_prometheusMutex; ///< Guards the endpoint against concurrent edits.

    /**
     * @brief Bring up the configuration interface, once, for the lifetime of the process.
     */
    void startControlService();

    /**
     * @brief Bring up the Prometheus endpoint, once, for the lifetime of the process.
     *
     * A failure is logged and does not stop the broker: metrics are auxiliary, and a port that
     * cannot be taken is a reason to lose the exporter, not the service it describes.
     */
    void startPrometheus();

    /**
     * @brief Bring up the OpenTelemetry export, once, for the lifetime of the process.
     *
     * The exporter is built with the controller and configured here; a collector that cannot
     * be reached costs pushes, not the broker.
     */
    void startOtlp();

    /**
     * @brief Bring up the metric history, once, for the lifetime of the process.
     *
     * The history is built with the controller and configured here; a file that cannot be
     * written costs samples, not the broker.
     */
    void startHistory();

    /**
     * @brief Bring up the alert rules, once, for the lifetime of the process.
     *
     * The engine is built with the controller and configured here; a rule that cannot be
     * evaluated costs events, not the broker.
     */
    void startAlerts();

    /**
     * @brief Whether this broker can serve clients, for /readyz.
     *
     * Under the same lock as brokerMetrics(): a probe must not name a server that is being
     * destroyed. Not ready while MQTT is stopped or while a cluster node does not hold its
     * lease - a node in that state refuses clients, so a load balancer should stop sending them.
     */
    [[nodiscard]] Readiness readiness() const;

    /**
     * @brief The address the configuration interface accepts connections on.
     *
     * The loopback address until the administrator has a password, and every address afterwards.
     * A server that has just been installed has no password on the administrator account and
     * admits it without one, which is safe only while nothing off this machine can reach the
     * interface; setting the password through the setup page is what opens it up.
     *
     * @return the address to bind the interface to.
     */
    [[nodiscard]] sptk::String controlServiceAddress() const;

    /**
     * @brief Keys the interface is served with, generating a self-signed pair if there is none.
     * @param logger            Where what happened is reported.
     * @return the keys, or empty when the interface is to be served over plain HTTP.
     */
    [[nodiscard]] std::shared_ptr<sptk::SSLKeys> webServiceKeys(const sptk::Logger& logger) const;

    /**
     * @brief Create a log engine based on the server settings.
     * @param settings          Server settings.
     * @param otlpExporter      The OpenTelemetry export, when log export is to wrap the engine;
     *                          may be null, in which case no export is wrapped.
     * @return Log engine.
     */
    static std::shared_ptr<sptk::LogEngine> makeLogEngine(const std::shared_ptr<Settings>& settings,
                                                          const std::shared_ptr<OtlpExporter>& otlpExporter);

};

} // namespace xmq
