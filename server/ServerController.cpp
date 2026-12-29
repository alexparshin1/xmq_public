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
#include "ServerController.h"
#include "JsonLogEngine.h"
#include "OSService.h"
#include "SystemdNotifier.h"

#include "BackupArchive.h"
#include "DiagnosticArchive.h"
#include "HostMetrics.h"
#include "SelfSignedCertificate.h"
#include "Settings/ClusterStore.h"
#include "Settings/UriSecret.h"
#include "Cluster/NodeIdentity.h"
#include "common/DirectoryNames.h"
#include "common/ListenerPort.h"
#include "MessageDelivery.h"

#include <sptk5/DateTime.h>
#include <sptk5/xdoc/Document.h>

#include <algorithm>
#include <cctype>
#include <ctime>
#include <thread>

using namespace std;
using namespace sptk;
using namespace xmq;

filesystem::path ServerController::logFilePath(const Settings& settings)
{
    const auto configured = filesystem::path(settings.m_logging.m_log_to.asString().c_str());

    // A name with no directory in it is a name, not a place: it belongs in the logs directory,
    // under the name that was asked for. This used to return <logs>/xmq_server.log whatever the
    // name was, so "log_to": "mybroker.log" quietly wrote to xmq_server.log instead - and the
    // same wrong rule was written out twice, here and in main.cpp, which is how they agreed.
    if (!configured.has_parent_path())
    {
        const auto name = configured.filename();
        auto       path = DirectoryNames::logsDirectory() / (name.empty() ? filesystem::path("xmq_server.log") : name);
        return path;
    }

    return configured;
}

shared_ptr<LogEngine> ServerController::makeLogEngine(const std::shared_ptr<Settings>& settings,
                                                      const std::shared_ptr<OtlpExporter>& otlpExporter)
{
    using enum LogEngine::Option;
    const auto serverLogPath = logFilePath(*settings);
    auto       serverLogPathStr = String(serverLogPath.string());

    filesystem::create_directories(serverLogPath.parent_path());

    // Appending, which is not the default: FileLogEngine overwrites unless told otherwise, so
    // every start of the service threw away the log of the run before it. That is exactly the
    // log worth having - a server is restarted because something went wrong, and restarting it
    // was destroying the record of what. It cost us the evidence once already.
    constexpr auto appendToLog = true;
    try
    {
        const auto logEngine = make_shared<FileLogEngine>(serverLogPathStr.c_str(), appendToLog);

        const auto json = !settings->m_logging.m_format.isNull() &&
                          settings->m_logging.m_format.asString().toLowerCase() == "json";
        const auto nodeName = settings->m_cluster.m_this_node.m_node_name.asString();
        shared_ptr<LogEngine> engine;
        if (json)
        {
            // The file engine only writes what the wrapper formats. Its own DATE/TIME/PRIORITY
            // prefixes would make the line invalid JSON, so it is left with ENABLE alone; the
            // wrapper's stdout option prints the same object to the console.
            logEngine->options({ENABLE});
            auto jsonEngine = make_shared<JsonLogEngine>(logEngine, nodeName);
            // The file engine writes the JSON; the wrapper prints the same line to stdout itself.
            // The base engine's STDOUT option would print the original text beside it.
            jsonEngine->options({ENABLE});
            jsonEngine->setStdout(true);
            engine = jsonEngine;
        }
        else
        {
            logEngine->option(STDOUT, true);
            logEngine->option(DATE, true);
            logEngine->option(TIME, true);
            logEngine->option(MILLISECONDS, true);
            engine = logEngine;
        }

        if (otlpExporter)
        {
            // The export sits outside the file: it sees the message with the logger prefixes
            // still on it, which is what it parses into attributes.
            const auto bridge = make_shared<OtlpLogBridge>(engine, otlpExporter, nodeName);
            // A plain engine prints the console copy in its own queue processing, which the
            // bridge replaces: the bridge calls saveMessage() on the inner engine and the inner
            // engine's queue (and its STDOUT option) never runs. Carry the console options on the
            // outer engine, or the broker goes quiet on stdout and journald sees nothing, while
            // the file log still fills. The JSON engine prints its own stdout copy in
            // saveMessage(), which the bridge calls, so it must not be printed a second time.
            if (!json)
            {
                logEngine->option(STDOUT, false);
                bridge->options({STDOUT, DATE, TIME, MILLISECONDS});
            }
            engine = bridge;
        }
        return engine;
    }
    catch (const Exception& exception)
    {
        // The log engine is the only thing that writes to stdout, so it is the only thing that
        // can report this failure. It is not quiet about it.
        cerr << "The log engine could not be created at " << serverLogPathStr << ": " << exception.what() << endl;
        throw;
    }
}

ServerController::ServerController(const shared_ptr<Settings>& settings)
    : m_settings(settings)
      , m_otlpExporter(make_shared<OtlpExporter>(
            [this]
            {
                return brokerMetrics();
            },
            settings->m_cluster.m_this_node.m_node_name.asString()))
      , m_history(make_shared<MetricsHistory>(
            [this]
            {
                return brokerMetrics();
            }))
      , m_alerts(make_shared<AlertEngine>(
            [this]
            {
                return brokerMetrics();
            }))
      , m_trace(make_shared<TraceManager>())
      , m_logEngine(makeLogEngine(settings, m_otlpExporter))
{
    m_otlpExporter->setLogEngine(m_logEngine);
    m_history->setLogEngine(m_logEngine);
    m_alerts->setLogEngine(m_logEngine);
}

ServerController::~ServerController()
{
    {
        const std::lock_guard lock(m_maintenanceThreadsMutex);
        for (auto& worker: m_maintenanceThreads)
        {
            if (worker.joinable())
            {
                worker.join();
            }
        }
        m_maintenanceThreads.clear();
    }
    // Stop the exporter while the controller and its log engine are still alive: its thread
    // calls back into brokerMetrics() on this object and reports failures through m_logEngine.
    // Clearing the log engine also breaks the exporter's reference to the bridge before the
    // members are destroyed.
    if (m_otlpExporter)
    {
        m_otlpExporter->apply(OtlpConfig {});
        m_otlpExporter->setLogEngine(nullptr);
    }
    // The history's thread calls back into brokerMetrics() on this object too, so it is stopped
    // before the members are destroyed.
    if (m_history)
    {
        m_history->apply(HistoryConfig {});
        m_history->setLogEngine(nullptr);
    }
    if (m_alerts)
    {
        m_alerts->apply(AlertsConfig {});
        m_alerts->setLogEngine(nullptr);
    }
}

const std::shared_ptr<LogEngine>& ServerController::getLogEngine() const
{
    return m_logEngine;
}

String ServerController::getServiceName() const
{
    return "XMQ Service";
}

String ServerController::getServiceDescription() const
{
    return "XMQ MQTT Server";
}

// Midnight after this one, as the calendar has it: today's date at 00:00, moved on a day and then
// rebuilt from the date that lands on. Rebuilding is what makes it midnight rather than "24 hours
// later" - across a daylight saving change those are an hour apart, and it is midnight that a log
// named for a date should be cut at.
namespace {
DateTime nextMidnight()
{
    short year = 0;
    short month = 0;
    short day = 0;
    short weekDay = 0;
    short yearDay = 0;

    DateTime::Now().decodeDate(&year, &month, &day, &weekDay, &yearDay);
    const auto tomorrow = DateTime(year, month, day) + chrono::hours(24);
    tomorrow.decodeDate(&year, &month, &day, &weekDay, &yearDay);
    return {year, month, day};
}
} // namespace

size_t ServerController::logsToKeep() const
{
    // A week of daily logs when the configuration does not say. Nothing said before, and the logs
    // simply accumulated; a default that keeps a week is what an operator would have set anyway.
    static constexpr size_t defaultKeptLogs = 7;

    const auto& keepLogs = m_settings->m_logging.m_keep_logs;
    if (keepLogs.isNull())
    {
        return defaultKeptLogs;
    }

    // Zero means no limit, as it does elsewhere in this configuration - max_queued_writes reads the
    // same way. Someone who wants every log kept says so, and nothing is deleted.
    const auto value = keepLogs.asInteger();
    return value > 0 ? static_cast<size_t>(value) : LogEngine::keepAllArchives;
}

std::filesystem::path ServerController::rotateLog()
{
    // Logged after the rotation, so the line lands in the new file and says where the old one
    // went. An engine with nothing to set aside - a log that is not a file of ours - returns an
    // empty path and is not worth a line.
    const auto archived = m_logEngine->rotate(logsToKeep());
    if (const Logger logger(*m_logEngine, "[Log] ");
        !archived.empty())
    {
        logger.info("Log rotated, yesterday's is " + String(archived.string()) + ".");
    }
    return archived;
}

void ServerController::scheduleLogRotation()
{
    m_logRotationEvent = m_logRotationTimer.fireAt(
        nextMidnight().timePoint(),
        [this]
        {
            rotateLog();
            scheduleLogRotation();
        });
}

void ServerController::startService()
{
    // Nothing may open a port until every configured one has been checked. The listeners are
    // created with SO_REUSEPORT, so a second broker otherwise binds the same ports successfully
    // and the kernel splits its clients between the two; the check has to happen while none of
    // this process's sockets exists, or its own listener would make the answer pass.
    for (const auto& listener: m_settings->m_connections.m_listener)
    {
        if (listener.m_protocol.asString().empty() ||
            (!listener.m_enable.isNull() && !listener.m_enable.asBool()))
        {
            continue;
        }

        // A Unix-domain listener has no port to check, and no SO_REUSEPORT to make a second bind
        // look successful: bind() refuses an existing path with EADDRINUSE on its own, and
        // Server::createMqttListeners() turns that into a message naming the owner before any
        // listener of this process opens. Checked there rather than twice.
        if (!listener.m_path.asString().empty() || listener.m_port.asInteger() <= 0)
        {
            continue;
        }

        const bool ipv6 = !listener.m_socket_domain.isNull() &&
                          listener.m_socket_domain.asString() == "ipv6";
        auto bindIP = listener.m_bind_ip.asString();
        if (ipv6 && (bindIP.empty() || bindIP == "0.0.0.0"))
        {
            bindIP = "::";
        }
        else if (bindIP.empty())
        {
            bindIP = "0.0.0.0";
        }
        checkListenerPortAvailable("Listener " + listener.m_name.asString() + " (" +
                                       listener.m_protocol.asString().toUpperCase() + ")",
                                   bindIP.c_str(), static_cast<uint16_t>(listener.m_port.asInteger()), ipv6);
    }

    if (const auto servicePort = m_settings->m_web_service.m_listener_port.asInteger(); servicePort > 0)
    {
        checkListenerPortAvailable("Configuration interface", controlServiceAddress().c_str(),
                                   static_cast<uint16_t>(servicePort));
    }

    // Nothing else trims the log: it is opened for appending, so that restarting the broker does
    // not destroy the record of why it was restarted, and without this it would grow for as long
    // as the service runs.
    scheduleLogRotation();

    // The engine the constructor built, not another one over the same file. Building a second
    // was how the first one's output got discarded.

    // The interface comes up first and stays up: it is how a server that will not start gets
    // diagnosed and corrected, so it must not depend on one having started.
    startControlService();

    // Like the interface, for the lifetime of the process rather than the broker's: a scrape
    // must be able to say that the broker is down.
    startPrometheus();

    // The same lifetime for the push export: a collector must be able to see the gap when the
    // broker is down, and the exporter is built once with the controller.
    startOtlp();

    // The same lifetime for the recorded history: the figures of a stopped node are what a chart
    // of the last hours is made of, and the sampler is built once with the controller.
    startHistory();

    // The same lifetime for the watch: a rule fires on the node that holds the figures, and the
    // engine is built once with the controller.
    startAlerts();

    if (string reason;
        !startServing(reason))
    {
        const Logger logger(*m_logEngine, "[Startup] ");
        logger.error("MQTT server did not start: " + reason + ".");
        logger.info("The configuration interface is running - correct the configuration there and start the server.");
    }
}

shared_ptr<SSLKeys> ServerController::webServiceKeys(const Logger& logger) const
{
    if (!m_settings->m_web_service.m_encrypted.asBool())
    {
        logger.warning("The configuration interface is set to plain HTTP. It carries the "
            "administrator's password and everything the server is configured with.");
        return {};
    }

    const filesystem::path certificateFile = m_settings->m_web_service.m_certfile.asString().c_str();
    const filesystem::path privateKeyFile = m_settings->m_web_service.m_keyfile.asString().c_str();

    try
    {
        // Made out to the address other machines reach this node at, not to the name this machine
        // calls itself: they are the same thing only on a server nobody connects to from outside.
        if (String description;
            SelfSignedCertificate::create(certificateFile, privateKeyFile,
                                          m_settings->nodeHostName(), description))
        {
            logger.info("Created a " + description + ".");
        }

        // Logged every start, not only when it was just created: a self-signed certificate is
        // worth accepting in a browser only if its fingerprint can be checked against something
        // that is not the browser.
        if (const auto description = SelfSignedCertificate::describe(certificateFile);
            !description.empty())
        {
            logger.info("Web GUI certificate: " + description + ".");
        }

        return make_shared<SSLKeys>(privateKeyFile, certificateFile);
    }
    catch (const Exception& exception)
    {
        // Served without encryption rather than not served at all. The interface is how a broken
        // installation is repaired - including the file permissions that usually cause this - and
        // an interface nobody can reach cannot repair anything. It is not quiet about it.
        logger.error("The configuration interface could not be encrypted: " + string(exception.what()) + ".");
        logger.error("Falling back to plain HTTP. Correct the certificate at " +
                     certificateFile.string() + " and restart to serve HTTPS again.");
        return {};
    }
}

String ServerController::controlServiceAddress() const
{
    constexpr auto everyAddress = "0.0.0.0";
    constexpr auto loopbackAddress = "127.0.0.1";
    return m_settings->administratorPasswordSet() ? everyAddress : loopbackAddress;
}

void ServerController::startControlService()
{
    if (m_controlServiceListener)
    {
        return;
    }

    const auto servicePort = m_settings->m_web_service.m_listener_port.asInteger();
    if (servicePort <= 0)
    {
        return;
    }

    const Logger logger(*m_logEngine, "[Startup] ");
    try
    {
        const auto sslKeys = webServiceKeys(logger);
        const auto bindAddress = controlServiceAddress();
        m_controlServiceListener = ControlServiceListener::factory(this, sslKeys, m_logEngine, bindAddress,
                                                                   static_cast<uint16_t>(servicePort),
                                                                   m_settings->m_web_service.m_whitelist.asString());
        // The scheme is named, not just the port: it is now the thing most likely to be wrong in
        // a browser's address bar.
        logger.info(format("Listening Web GUI on {}:{} ({}).", bindAddress.c_str(), servicePort,
                           sslKeys ? "https" : "http"));

        // Said at every start until a password is set, because it explains both halves of what
        // an installation looks like before then: an interface that answers on this machine and
        // nowhere else, and an administrator account that lets anyone in who reaches it.
        if (!m_settings->administratorPasswordSet())
        {
            logger.warning("No password is set for the '" + String(Settings::administratorUsername()) +
                           "' account. Until one is, the Web GUI answers on this machine only, at " +
                           // The address, not the name: the interface listens on IPv4 only, and
                           // "localhost" resolves to ::1 first on a current Windows - so the name
                           // sends the first connection attempt where nothing is listening.
                           String(sslKeys ? "https" : "http") + "://127.0.0.1:" + to_string(servicePort) +
                           " - open it and set the password.");
        }
    }
    catch (const std::exception& exception)
    {
        logger.error("Configuration interface did not start: " + string(exception.what()) + ".");
    }
}

void ServerController::startPrometheus()
{
    if (m_prometheusExporter)
    {
        return;
    }

    string reason;
    if (!applyPrometheusSettings(reason))
    {
        const Logger logger(*m_logEngine, "[Startup] ");
        logger.error("Prometheus endpoint did not start: " + reason);
    }
}

bool ServerController::applyPrometheusSettings(std::string& reason)
{
    const scoped_lock lock(m_prometheusMutex);

    // Nothing is reused: a changed address, port or enabled flag is applied by replacing the
    // listener, the same way the configuration interface replaces its socket.
    if (m_prometheusExporter)
    {
        m_prometheusExporter->stop();
        m_prometheusExporter.reset();
    }

    const auto& configuration = m_settings->m_prometheus;
    if (configuration.isNull() || configuration.m_enabled.isNull() || !configuration.m_enabled.asBool())
    {
        return true;
    }

    const auto bindAddress = configuration.m_bind_ip.asString().empty()
                                 ? String("0.0.0.0")
                                 : configuration.m_bind_ip.asString();
    const auto port = static_cast<uint16_t>(configuration.m_port.isNull() ? 9184
                                                                        : configuration.m_port.asInteger());
    const auto username = configuration.m_username.isNull() ? String() : configuration.m_username.asString();
    const auto passwordHash = configuration.m_password.isNull() ? String() : configuration.m_password.asString();
    if (!username.empty() && passwordHash.empty())
    {
        reason = bindAddress + ":" + to_string(port) + ": a username is set without a password.";
        return false;
    }

    try
    {
        // Before the exporter's own socket exists, for the same reason the MQTT listeners are
        // checked before theirs: once it is open the check can no longer see a conflict.
        checkListenerPortAvailable("Prometheus endpoint", bindAddress.c_str(), port);
        auto exporter = make_unique<PrometheusExporter>(
            [this]
            {
                return brokerMetrics();
            },
            m_settings->m_cluster.m_this_node.m_node_name.asString(), m_logEngine, bindAddress, port,
            username.c_str(), passwordHash.c_str(),
            [this]
            {
                return readiness();
            },
            [this]
            {
                return alertStates();
            });
        exporter->start();
        m_prometheusExporter = std::move(exporter);

        if (m_logEngine)
        {
            const Logger logger(*m_logEngine, "[Startup] ");
            logger.info("Listening Prometheus on " + bindAddress + ":" + to_string(port) + ".");
        }
        return true;
    }
    catch (const std::exception& exception)
    {
        // Metrics are auxiliary. A port that cannot be taken loses the exporter, not the broker
        // it was going to describe - and the caller says which address could not be used.
        reason = bindAddress + ":" + to_string(port) + ": " + exception.what();
        return false;
    }
}

bool ServerController::prometheusListening() const
{
    const scoped_lock lock(m_prometheusMutex);
    return m_prometheusExporter != nullptr;
}

void ServerController::startOtlp()
{
    string reason;
    applyOtlpSettings(reason);
}

void ServerController::applyOtlpSettings(std::string& reason)
{
    OtlpConfig config;
    const auto& configuration = m_settings->m_otlp;
    if (!configuration.isNull())
    {
        config.enabled = !configuration.m_enabled.isNull() && configuration.m_enabled.asBool();
        config.endpoint = configuration.m_endpoint.isNull() ? string() : configuration.m_endpoint.asString();
        config.intervalSeconds = configuration.m_interval_seconds.isNull()
                                     ? 60
                                     : static_cast<int>(configuration.m_interval_seconds.asInteger());
        config.username = configuration.m_username.isNull() ? string() : configuration.m_username.asString();
        config.password = configuration.m_password.isNull() ? string() : configuration.m_password.asString();
        config.logsEnabled = !configuration.m_logs_enabled.isNull() && configuration.m_logs_enabled.asBool();
        config.logMinPriority = static_cast<int>(configuration.m_log_min_priority.isNull()
                                                     ? LogEngine::priorityFromName(String("info"))
                                                     : LogEngine::priorityFromName(configuration.m_log_min_priority.asString()));
        config.caFile = configuration.m_ca_file.isNull() ? string() : configuration.m_ca_file.asString();
    }

    const auto wasActive = m_otlpExporter->active();
    if (config.enabled && config.endpoint.empty())
    {
        reason = "otlp.enabled is set without an endpoint.";
        m_otlpExporter->apply(OtlpConfig {});
    }
    else
    {
        m_otlpExporter->apply(config);
    }

    if (!m_logEngine)
    {
        return;
    }
    const Logger logger(*m_logEngine, "[Startup] ");
    if (config.enabled)
    {
        if (m_otlpExporter->active())
        {
            logger.info("Exporting OpenTelemetry to " + config.endpoint + ".");
        }
        else
        {
            // The interface and the file loader both refuse an endpoint the exporter cannot
            // open, so this is the belt-and-braces case: a configuration written by hand.
            if (reason.empty())
            {
                reason = config.endpoint + ": the endpoint could not be used.";
            }
            logger.error("The OpenTelemetry export did not start: " + reason);
        }
    }
    else if (wasActive)
    {
        logger.info("The OpenTelemetry export is stopped.");
    }
}

bool ServerController::otlpActive() const
{
    // The exporter object is built once with the controller; active() is an atomic read.
    return m_otlpExporter && m_otlpExporter->active();
}

void ServerController::startHistory()
{
    string reason;
    applyHistorySettings(reason);
}

void ServerController::applyHistorySettings(std::string& reason)
{
    const auto values = m_settings->historySettings();

    HistoryConfig config;
    config.enabled = !values.m_enabled.isNull() && values.m_enabled.asBool();
    config.database = m_settings->accountsPool();
    config.nodeId = m_settings->nodeIdentity().c_str();

    const auto wasActive = m_history->active();
    m_history->apply(config);

    if (!m_logEngine)
    {
        return;
    }
    const Logger logger(*m_logEngine, "[Startup] ");
    if (config.enabled)
    {
        if (m_history->active())
        {
            logger.info("Recording the metric history to table " + String(MetricsHistory::TableName) +
                        " in the configuration database every 5 minutes, keeping 24 hours.");
        }
        else
        {
            if (reason.empty())
            {
                reason = m_history->lastError();
                if (reason.empty())
                {
                    reason = "the configuration database is not available.";
                }
            }
            logger.error("The metric history did not start: " + reason);
        }
    }
    else if (wasActive)
    {
        logger.info("The metric history is stopped.");
    }
}

bool ServerController::historyActive() const
{
    // The history object is built once with the controller; active() is an atomic read.
    return m_history && m_history->active();
}

void ServerController::startAlerts()
{
    applyAlertsSettings();
}

void ServerController::applyAlertsSettings()
{
    const auto values = m_settings->alertsSettings();

    AlertsConfig config;
    config.enabled = !values.m_enabled.isNull() && values.m_enabled.asBool();
    for (const auto& rule: values.m_rules)
    {
        AlertRuleConfig resolved;
        resolved.name = std::string(rule.m_name.asString().c_str());
        resolved.metric = std::string(rule.m_metric.asString().c_str());
        resolved.condition = std::string(rule.m_condition.asString().c_str());
        resolved.threshold = rule.m_threshold.asFloat();
        resolved.durationSeconds = rule.m_duration_seconds.isNull()
                                      ? AlertEngine::IntervalSeconds
                                      : static_cast<int>(rule.m_duration_seconds.asInteger());
        config.rules.push_back(std::move(resolved));
    }

    const auto wasActive = m_alerts->active();
    m_alerts->apply(config);

    if (!m_logEngine)
    {
        return;
    }
    const Logger logger(*m_logEngine, "[Startup] ");
    if (config.enabled)
    {
        if (m_alerts->active())
        {
            logger.info("Evaluating " + std::to_string(config.rules.size()) + " alert rules.");
        }
    }
    else if (wasActive)
    {
        logger.info("The alert rules are stopped.");
    }
}

bool ServerController::alertsActive() const
{
    // The engine object is built once with the controller; active() is an atomic read.
    return m_alerts && m_alerts->active();
}

std::vector<AlertStateView> ServerController::alertStates() const
{
    return m_alerts ? m_alerts->states() : std::vector<AlertStateView> {};
}

std::shared_ptr<TraceManager> ServerController::traceManager() const
{
    return m_trace;
}

std::string ServerController::createDiagnosticArchive(std::string& fileName)
{
    const auto settings = m_settings;
    if (!settings)
    {
        throw Exception("The node settings are not available.");
    }

    const auto now = DateTime::Now();
    const std::string createdAt(now.isoDateTimeString(DateTime::PrintAccuracy::MILLISECONDS, true).c_str());
    const std::string nodeName(settings->m_cluster.m_this_node.m_node_name.asString().c_str());
    const std::string nodeHost(settings->m_cluster.m_this_node.m_host_port.asString().c_str());
    const std::string version(Server::getVersion().c_str());
    const auto configurationPath = settings->configurationPath();
    std::string nodeId;
    if (!configurationPath.empty())
    {
        try
        {
            nodeId = std::string(cluster::NodeIdentity::load(
                filesystem::path(configurationPath).replace_filename(cluster::NodeIdentity::FileName)).c_str());
        }
        catch (const std::exception&)
        {
        }
    }
    bool serverRunning = false;
    {
        const scoped_lock lock(m_mutex);
        serverRunning = m_xmqServer != nullptr;
    }

    auto safeNode = nodeName.empty() ? string("node") : nodeName;
    for (auto& character: safeNode)
    {
        if (!isalnum(static_cast<unsigned char>(character)) && character != '-' && character != '_')
        {
            character = '_';
        }
    }
    auto safeStamp = createdAt;
    for (auto& character: safeStamp)
    {
        if (character == ':' || character == '.')
        {
            character = '-';
        }
    }
    fileName = "diagnostics-" + safeNode + "-" + safeStamp + ".zip";

    const auto toJson = [](xdoc::Document& document)
    {
        Buffer output;
        document.exportTo(xdoc::DataFormat::JSON, output, true);
        return std::string(output.c_str(), output.bytes());
    };

    std::vector<DiagnosticFile> files;

    files.push_back({"configuration.json", settings->redactedConfigurationJson()});

    {
        xdoc::Document document;
        const auto root = document.root();
        root->set("name", nodeName);
        root->set("node_id", nodeId);
        root->set("host_port", nodeHost);
        root->set("server_version", version);
        root->set("configuration_file", configurationPath.string());
        root->set("server_running", serverRunning);
        root->set("created_at", createdAt);
        files.push_back({"node.json", toJson(document)});
    }

    {
        xdoc::Document document;
        const auto root = document.root();
        root->set("created_at", createdAt);
        root->set("server_running", serverRunning);
        if (const auto broker = brokerMetrics())
        {
            const auto node = root->pushNode("broker");
            node->set("clients_connected", static_cast<int64_t>(broker->clientsConnected));
            node->set("clients_disconnected", static_cast<int64_t>(broker->clientsDisconnected));
            node->set("clients_maximum", static_cast<int64_t>(broker->clientsMaximum));
            node->set("clients_total", static_cast<int64_t>(broker->clientsTotal));
            node->set("messages_received", static_cast<int64_t>(broker->messagesReceived));
            node->set("messages_sent", static_cast<int64_t>(broker->messagesSent));
            node->set("publish_received", static_cast<int64_t>(broker->publishReceived));
            node->set("publish_sent", static_cast<int64_t>(broker->publishSent));
            node->set("publish_dropped", static_cast<int64_t>(broker->publishDropped));
            node->set("publish_duplicate", static_cast<int64_t>(broker->publishDuplicate));
            node->set("publish_rate_limited", static_cast<int64_t>(broker->publishRateLimited));
            node->set("sparkplug_invalid_payloads", static_cast<int64_t>(broker->sparkplugInvalidPayloads));
            node->set("messages_retained", static_cast<int64_t>(broker->messagesRetained));
            node->set("messages_stored", static_cast<int64_t>(broker->messagesStored));
            node->set("bytes_received", static_cast<int64_t>(broker->bytesReceived));
            node->set("bytes_sent", static_cast<int64_t>(broker->bytesSent));
            node->set("subscriptions", static_cast<int64_t>(broker->subscriptions));
            node->set("cluster_messages_received", static_cast<int64_t>(broker->clusterMessagesReceived));
            node->set("queue_receive", static_cast<int64_t>(broker->queueReceive));
            node->set("queue_send", static_cast<int64_t>(broker->queueSend));
            node->set("queue_delivery", static_cast<int64_t>(broker->queueDelivery));
            node->set("write_capacity_pauses", static_cast<int64_t>(broker->writeCapacityPauses));
            node->set("write_capacity_paused_sessions", static_cast<int64_t>(broker->writeCapacityPausedSessions));
            node->set("cluster_enabled", static_cast<int64_t>(broker->clusterEnabled));
            node->set("cluster_nodes", static_cast<int64_t>(broker->clusterNodes));
            node->set("cluster_connected_peers", static_cast<int64_t>(broker->clusterConnectedPeers));
            node->set("cluster_links", static_cast<int64_t>(broker->clusterLinks));
            node->set("uptime_seconds", static_cast<int64_t>(broker->uptimeSeconds));
        }
        HostMetrics hostMetrics;
        const auto host = hostMetrics.read();
        if (host.m_available)
        {
            const auto node = root->pushNode("host");
            node->set("available", true);
            node->set("cpu_percent_total", host.m_cpuPercentTotal);
            node->set("cpu_percent_process", host.m_cpuPercentProcess);
            node->set("cpu_cores", static_cast<int64_t>(host.m_cpuCores));
            node->set("memory_used", static_cast<int64_t>(host.m_memoryUsed));
            node->set("memory_available", static_cast<int64_t>(host.m_memoryAvailable));
            node->set("memory_total", static_cast<int64_t>(host.m_memoryTotal));
            node->set("memory_used_by_process", static_cast<int64_t>(host.m_memoryUsedByProcess));
            node->set("process_uptime_seconds", static_cast<int64_t>(host.m_processUptimeSeconds));
        }
        files.push_back({"statistics.json", toJson(document)});
    }

    {
        xdoc::Document document;
        const auto root = document.root();
        root->set("cluster_enabled",
                  !settings->m_cluster.m_enabled.isNull() && settings->m_cluster.m_enabled.asBool());
        root->set("this_node_name", nodeName);
        root->set("this_node_host", nodeHost);
        root->set("this_node_id", nodeId);
        try
        {
            const auto store = settings->clusterStore();
            if (!store)
            {
                root->set("database_available", false);
            }
            else
            {
                root->set("database_available", true);
                const auto nodes = root->pushNode("nodes", xdoc::Node::Type::Array);
                for (const auto& stored: store->nodes())
                {
                    const auto item = nodes->pushNode("", xdoc::Node::Type::Object);
                    item->set("node_id", std::string(stored.m_nodeId.c_str()));
                    item->set("name", std::string(stored.m_name.c_str()));
                    item->set("host_port", std::string(stored.m_hostPort.c_str()));
                    item->set("state", std::string(stored.m_state.c_str()));
                    item->set("last_error", std::string(stored.m_lastError.c_str()));
                    item->set("cluster_enabled", stored.m_clusterEnabled);
                    item->set("lease_seconds", stored.m_leaseSeconds);
                    item->set("links", stored.m_links);
                    item->set("redis_uri", UriSecret::hidden(std::string(stored.m_redisUri.c_str())));
                    item->set("database_uri", UriSecret::hidden(std::string(stored.m_databaseUri.c_str())));
                }
            }
        }
        catch (const std::exception& error)
        {
            root->set("database_available", false);
            root->set("error", std::string(error.what()));
        }
        files.push_back({"cluster.json", toJson(document)});
    }

    {
        xdoc::Document document;
        const auto root = document.root();
        root->set("server_running", serverRunning);
        const auto list = root->pushNode("extensions", xdoc::Node::Type::Array);
        const auto redactValue = [](const ExtensionHost::SettingDescription& setting)
        {
            if (setting.m_value.empty())
            {
                return std::string();
            }
            std::string lower = setting.m_name;
            std::transform(lower.begin(), lower.end(), lower.begin(),
                           [](const unsigned char character)
                           {
                               return static_cast<char>(tolower(character));
                           });
            if (setting.m_type == XMQ_SETTING_SECRET ||
                lower.find("password") != std::string::npos ||
                lower.find("secret") != std::string::npos ||
                (lower.size() >= 5 && lower.ends_with("token")) ||
                lower.find("api_key") != std::string::npos)
            {
                return std::string("*****");
            }
            if (setting.m_value.find("://") != std::string::npos)
            {
                return UriSecret::hidden(setting.m_value);
            }
            return setting.m_value;
        };
        for (const auto& extension: describeExtensions())
        {
            const auto item = list->pushNode("", xdoc::Node::Type::Object);
            item->set("name", extension.m_name);
            item->set("instance", extension.m_extensionInstance);
            item->set("display_name", extension.m_displayName);
            item->set("version", extension.m_version);
            item->set("group", extension.m_group);
            item->set("page", extension.m_page);
            item->set("running", extension.m_running);
            item->set("enabled", extension.m_extensionEnabled);
            item->set("configuration_enabled", extension.m_configurationEnabled);
            item->set("required", extension.m_required);
            item->set("capabilities", static_cast<int>(extension.m_capabilities));
            item->set("events_delivered", static_cast<int64_t>(extension.m_eventsDelivered));
            item->set("messages_delivered", static_cast<int64_t>(extension.m_messagesDelivered));
            item->set("messages_dropped", static_cast<int64_t>(extension.m_messagesDropped));
            item->set("logs_delivered", static_cast<int64_t>(extension.m_logsDelivered));
            item->set("logs_dropped", static_cast<int64_t>(extension.m_logsDropped));
            const auto settingsNode = item->pushNode("settings", xdoc::Node::Type::Array);
            for (const auto& setting: extension.m_settings)
            {
                const auto field = settingsNode->pushNode("", xdoc::Node::Type::Object);
                field->set("name", setting.m_name);
                field->set("type", static_cast<int>(setting.m_type));
                field->set("value", redactValue(setting));
            }
        }
        files.push_back({"extensions.json", toJson(document)});
    }

    error_code errorCode;
    const auto logPath = logFilePath(*settings);
    if (filesystem::is_regular_file(logPath, errorCode))
    {
        const auto logName = logPath.filename().string();
        files.push_back({"logs/" + logName, readDiagnosticFileTail(logPath, 5U * 1024U * 1024U)});
        const auto logsDirectory = logPath.parent_path();
        if (!logsDirectory.empty() && filesystem::is_directory(logsDirectory, errorCode))
        {
            std::vector<std::pair<filesystem::file_time_type, filesystem::path>> rotated;
            for (const auto& entry: filesystem::directory_iterator(logsDirectory, errorCode))
            {
                if (errorCode || !entry.is_regular_file(errorCode))
                {
                    continue;
                }
                const auto name = entry.path().filename().string();
                if (name.starts_with(logName + "."))
                {
                    rotated.emplace_back(filesystem::last_write_time(entry.path(), errorCode), entry.path());
                }
            }
            std::sort(rotated.begin(), rotated.end(), [](const auto& left, const auto& right)
            {
                return left.first > right.first;
            });
            for (size_t index = 0; index < rotated.size() && index < 2; ++index)
            {
                files.push_back({"logs/" + rotated[index].second.filename().string(),
                                 readDiagnosticFileTail(rotated[index].second, 2U * 1024U * 1024U)});
            }
        }
    }
    const auto auditPath = settings->auditFilePath();
    if (!auditPath.empty() && filesystem::is_regular_file(auditPath, errorCode) &&
        auditPath != logPath)
    {
        files.push_back({"logs/" + auditPath.filename().string(),
                         readDiagnosticFileTail(auditPath, 1024U * 1024U)});
    }
    if (const auto pool = settings->accountsPool(); pool && !nodeId.empty())
    {
        try
        {
            std::vector<MetricsSample> samples;
            MetricsHistory::read(pool, nodeId, MetricHistoryRetentionHours, samples);
            if (!samples.empty())
            {
                files.push_back({"metrics-history.jsonl", MetricsHistory::jsonLines(samples)});
            }
        }
        catch (const std::exception&)
        {
            // The archive is still useful without the history when the configuration database
            // cannot be read; the manifest lists what it does contain.
        }
    }

    {
        xdoc::Document document;
        const auto root = document.root();
        root->set("format", "xmq-diagnostic-archive");
        root->set("version", 1);
        root->set("created_at", createdAt);
        root->set("node_name", nodeName);
        root->set("node_id", nodeId);
        root->set("server_version", version);
        root->set("configuration_file", configurationPath.string());
        root->set("configuration_database",
                  "Redacted configuration and cluster membership are included as JSON; the accounts "
                  "database itself is not copied, because it holds password verifiers and tokens.");
        const auto contents = root->pushNode("contents", xdoc::Node::Type::Array);
        for (const auto& file: files)
        {
            const auto item = contents->pushNode("", xdoc::Node::Type::Object);
            item->set("path", file.path);
            item->set("size_bytes", static_cast<int64_t>(file.content.size()));
        }
        files.insert(files.begin(), {"manifest.json", toJson(document)});
    }

    return buildDiagnosticZip(files);
}

namespace {

struct ClusterTopology
{
    int64_t                                       term {0};
    std::vector<cluster::Coordinator::Member>     members;
    std::string                                   signature;
};

std::string topologySignature(const std::vector<cluster::Coordinator::Member>& members)
{
    std::string signature;
    for (const auto& member: members)
    {
        signature += member.m_nodeId;
        signature += '|';
        signature += member.m_name;
        signature += '|';
        signature += member.m_hostPort;
        signature += '|';
        signature += member.m_alive ? '1' : '0';
        signature += ';';
    }
    return signature;
}

ClusterTopology readClusterTopology(cluster::Cluster& cluster)
{
    auto* coordinator = cluster.coordinator();
    if (coordinator == nullptr || !coordinator->isParticipating())
    {
        throw Exception("This node is not taking part in a cluster coordinator.");
    }
    ClusterTopology topology;
    topology.term = coordinator->term();
    topology.members = coordinator->members();
    topology.signature = topologySignature(topology.members);
    return topology;
}

void requireClusterMembersAlive(const ClusterTopology& topology, const char* operation)
{
    for (const auto& member: topology.members)
    {
        if (!member.m_alive)
        {
            throw Exception("A cluster " + std::string(operation) + " requires every member to be running: node '" +
                            member.m_name + "' is offline.");
        }
    }
}

void verifyClusterTopology(cluster::Cluster& cluster, const ClusterTopology& expected, const char* operation)
{
    const auto current = readClusterTopology(cluster);
    if (current.term != expected.term || current.signature != expected.signature)
    {
        throw Exception("Cluster topology or coordinator term changed during " + std::string(operation) +
                        "; the operation was aborted.");
    }
}

} // namespace

std::string ServerController::createBackupArchive(std::string& fileName)
{
    const auto settings = m_settings;
    if (!settings)
    {
        throw Exception("The node settings are not available.");
    }
    const bool clusterEnabled = !settings->m_cluster.m_enabled.isNull() &&
                                settings->m_cluster.m_enabled.asBool();
    if (!clusterEnabled)
    {
        const std::lock_guard maintenance(m_maintenanceMutex);
        const bool wasPaused = m_mqttPaused.load(std::memory_order_acquire);
        if (!wasPaused)
        {
            pauseMqtt();
        }
        std::string content;
        try
        {
            {
                const scoped_lock lock(m_mutex);
                StorageBackend*  storage = m_xmqServer ? m_xmqServer->getStorageBackend().get() : nullptr;
                const auto       result = xmq::createBackupArchive(*settings, storage);
                fileName = result.fileName;
                content = result.content;
            }
        }
        catch (...)
        {
            if (!wasPaused)
            {
                resumeMqtt();
            }
            throw;
        }
        if (!wasPaused)
        {
            resumeMqtt();
        }
        return content;
    }

    const std::lock_guard maintenance(m_maintenanceMutex);
    const auto          server = getServer();
    if (!server)
    {
        throw Exception("A cluster backup requires the MQTT server to be running.");
    }
    const auto cluster = server->getCluster();
    if (!cluster)
    {
        throw Exception("A cluster backup requires the cluster link manager.");
    }
    const auto redis = server->getRedisStorage();
    if (!redis)
    {
        throw Exception("A cluster backup requires the shared Redis storage.");
    }

    const auto topology = readClusterTopology(*cluster);
    requireClusterMembersAlive(topology, "backup");

    const bool wasPaused = m_mqttPaused.load(std::memory_order_acquire);
    bool       localPaused = false;
    std::vector<std::string> pausedPeers;
    const auto localName = server->getNodeName();
    const auto localNodeId = cluster->nodeId();

    const auto resumeAll = [&]() noexcept
    {
        for (const auto& name: pausedPeers)
        {
            try
            {
                (void) cluster->sendMaintenanceRequest(name, "resume", {}, std::chrono::seconds(5));
            }
            catch (...)
            {
            }
        }
        pausedPeers.clear();
        if (localPaused)
        {
            try
            {
                resumeMqtt();
            }
            catch (...)
            {
            }
            localPaused = false;
        }
    };

    std::string content;
    try
    {
        if (!wasPaused)
        {
            localPaused = true;
            pauseMqtt();
        }
        constexpr auto pauseTimeout = std::chrono::seconds(120);
        for (const auto& member: topology.members)
        {
            if (member.m_name == localName)
            {
                continue;
            }
            pausedPeers.push_back(member.m_name);
            const auto reply = cluster->sendMaintenanceRequest(member.m_name, "pause", {}, pauseTimeout);
            if (!reply.success)
            {
                throw Exception("Can't pause cluster node '" + member.m_name + "' for backup: " + reply.error);
            }
            if (!reply.nodeId.empty() && reply.nodeId != member.m_nodeId)
            {
                throw Exception("Cluster node '" + member.m_name + "' answered as node " + reply.nodeId +
                                " instead of " + member.m_nodeId + "; backup aborted.");
            }
        }
        verifyClusterTopology(*cluster, topology, "the backup pause barrier");

        ClusterBackupSnapshot snapshot;
        snapshot.clusterId = redis->storageIdentity(true);
        snapshot.term = to_string(topology.term);
        map<string, ClusterBackupNode> bundles;
        bundles[localNodeId] = {localNodeId, localName, createLocalNodeArtefacts(*settings)};
        for (const auto& member: topology.members)
        {
            if (member.m_name == localName)
            {
                continue;
            }
            const auto reply = cluster->sendMaintenanceRequest(member.m_name, "local_artefacts", {},
                                                               std::chrono::seconds(60));
            if (!reply.success)
            {
                throw Exception("Can't collect local artefacts from node '" + member.m_name + "': " + reply.error);
            }
            if (!reply.nodeId.empty() && reply.nodeId != member.m_nodeId)
            {
                throw Exception("Local artefacts from '" + member.m_name + "' came from node " + reply.nodeId +
                                " instead of " + member.m_nodeId + ".");
            }
            if (reply.data.empty())
            {
                throw Exception("Cluster node '" + member.m_name + "' returned no local artefacts.");
            }
            bundles[member.m_nodeId] = {member.m_nodeId, member.m_name, reply.data};
        }
        for (const auto& member: topology.members)
        {
            const auto found = bundles.find(member.m_nodeId);
            if (found == bundles.end())
            {
                throw Exception("Cluster backup is missing local artefacts for node '" + member.m_name + "'.");
            }
            snapshot.nodes.push_back(found->second);
        }
        verifyClusterTopology(*cluster, topology, "local artefacts collection");

        {
            const scoped_lock lock(m_mutex);
            if (!m_xmqServer)
            {
                throw Exception("The MQTT server stopped during backup.");
            }
            StorageBackend* storage = m_xmqServer->getStorageBackend().get();
            const auto      result = xmq::createBackupArchive(*settings, storage, &snapshot);
            fileName = result.fileName;
            content = result.content;
        }
        verifyClusterTopology(*cluster, topology, "the backup snapshot");
    }
    catch (...)
    {
        resumeAll();
        throw;
    }
    resumeAll();
    return content;
}

std::string ServerController::createTemplateArchive(std::string& fileName)
{
    const auto settings = m_settings;
    if (!settings)
    {
        throw Exception("The node settings are not available.");
    }
    const auto result = xmq::createTemplateArchive(*settings);
    fileName = result.fileName;
    return result.content;
}

void ServerController::installMaintenanceHandler(Server& server)
{
    if (const auto cluster = server.getCluster())
    {
        cluster->setMaintenanceHandler(
            [this](const std::string& action, const std::string& payload)
            {
                return handleClusterMaintenance(action, payload);
            });
    }
}

cluster::MaintenanceReply ServerController::handleClusterMaintenance(const std::string& action,
                                                                     const std::string& payload)
{
    cluster::MaintenanceReply reply;
    try
    {
        if (action == "pause")
        {
            pauseMqtt();
            reply.success = true;
        }
        else if (action == "resume")
        {
            resumeMqtt();
            reply.success = true;
        }
        else if (action == "restore_local")
        {
            const auto settings = m_settings;
            if (!settings)
            {
                throw Exception("The node settings are not available.");
            }
            restoreLocalNodeArtefacts(*settings, payload);
            // Publish the reply before the server goes down: a link that carries the answer must
            // not be torn down under the reply. The reload itself runs just after.
            std::thread worker(
                [this]
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(250));
                    std::string reason;
                    if (!reloadConfiguration(reason))
                    {
                        const Logger logger(*m_logEngine, "[Maintenance] ");
                        logger.error("Configuration reload after cluster restore failed: " + reason + ".");
                    }
                });
            {
                const std::lock_guard lock(m_maintenanceThreadsMutex);
                m_maintenanceThreads.push_back(std::move(worker));
            }
            reply.success = true;
        }
        else
        {
            reply.error = "Unknown cluster maintenance action '" + action + "'.";
        }
    }
    catch (const Exception& error)
    {
        reply.success = false;
        reply.error = error.message().c_str();
    }
    catch (const std::exception& error)
    {
        reply.success = false;
        reply.error = error.what();
    }
    return reply;
}

Readiness ServerController::readiness() const
{
    const scoped_lock lock(m_mutex);

    if (!m_xmqServer)
    {
        return {false, "MQTT is not running"};
    }

    if (const auto cluster = m_xmqServer->cluster(); cluster && !cluster->isOnline())
    {
        return {false, "the cluster lease is not held"};
    }

    return {true, {}};
}

std::optional<BrokerMetrics> ServerController::brokerMetrics() const
{
    const scoped_lock lock(m_mutex);
    if (!m_xmqServer)
    {
        return std::nullopt;
    }

    const auto* statistics = m_xmqServer->systemStatistics();
    if (!statistics)
    {
        return std::nullopt;
    }

    using enum SystemStatistics::SysTopicKind;

    BrokerMetrics metrics;
    metrics.clientsConnected = statistics->getValue(BrokerClientsConnected);
    metrics.clientsDisconnected = statistics->getValue(BrokerClientsDisconnected);
    metrics.clientsMaximum = statistics->getValue(BrokerClientsMaximum);
    metrics.clientsTotal = statistics->getValue(BrokerClientsTotal);
    metrics.messagesReceived = statistics->getValue(BrokerMessagesReceived);
    metrics.messagesSent = statistics->getValue(BrokerMessagesSent);
    metrics.publishReceived = statistics->getValue(BrokerMessagesPublishReceived);
    metrics.publishSent = statistics->getValue(BrokerMessagesPublishSent);
    metrics.publishDropped = statistics->getValue(BrokerMessagesPublishDropped);
    metrics.publishDuplicate = statistics->getValue(BrokerMessagesDuplicate);
    metrics.publishRateLimited = statistics->getValue(BrokerMessagesRateLimited);
    metrics.sparkplugInvalidPayloads = statistics->getValue(BrokerSparkplugInvalidPayloads);
    metrics.messagesRetained = statistics->getValue(BrokerMessagesRetainedCount);
    metrics.messagesStored = statistics->getValue(BrokerMessagesStored);
    metrics.bytesReceived = statistics->getValue(BrokerLoadBytesReceived);
    metrics.bytesSent = statistics->getValue(BrokerLoadBytesSent);
    metrics.subscriptions = statistics->getValue(BrokerSubscriptionsCount);
    metrics.clusterMessagesReceived = statistics->getValue(BrokerClusterMessagesReceived);
    metrics.queueReceive = statistics->getValue(BrokerQueuesReceive);
    metrics.queueSend = statistics->getValue(BrokerQueuesSend);
    metrics.queueDelivery = statistics->getValue(BrokerQueuesDelivery);
    metrics.writeCapacityPauses = MessageDelivery::writeCapacityPauses();
    metrics.writeCapacityPausedSessions = MessageDelivery::pausedSessionCount();
    metrics.uptimeSeconds = statistics->brokerUptimeSeconds();

    metrics.clusterEnabled = !m_settings->m_cluster.m_enabled.isNull() && m_settings->m_cluster.m_enabled.asBool();
    if (const auto cluster = m_xmqServer->cluster())
    {
        const auto clusterSettings = cluster->getClusterSettings();
        metrics.clusterNodes = clusterSettings.m_nodes.size();
        metrics.clusterConnectedPeers = cluster->connectedPeerCount();
        for (const auto& node : clusterSettings.m_nodes)
        {
            if (node.m_node_name.asString() != clusterSettings.m_this_node.m_node_name.asString())
            {
                metrics.clusterLinks += cluster->linkCountOf(node.m_node_name.asString());
            }
        }
    }
    return metrics;
}

ExtensionHost::Report ServerController::reloadExtensions()
{
    const scoped_lock lock(m_mutex);

    if (!m_xmqServer)
    {
        // The extensions live in the server, so there are none to reconfigure while it is stopped -
        // and starting it reads the configuration afresh anyway.
        throw Exception("The MQTT server is not running, so there are no extensions loaded");
    }
    return m_xmqServer->reloadExtensions();
}

std::string ServerController::reloadAccounts()
{
    const scoped_lock lock(m_mutex);

    // Read first: an accounts store that cannot be answered leaves the ones in memory untouched,
    // and a caller that logs the error has nothing stale to undo.
    const auto where = m_settings->reloadAccounts();

    if (m_xmqServer)
    {
        // The verification cache, the topic-permission rules and every extension that cached an
        // account answer go with it. A broker that answers CONNECT from a cache nobody told about
        // the change is the reason this call exists.
        m_xmqServer->accountsChanged();
    }
    return where;
}

vector<ExtensionHost::Description> ServerController::describeExtensions()
{
    const scoped_lock lock(m_mutex);

    // Empty rather than an error: extensions live inside the server, so a stopped broker has none
    // loaded, and the screen showing nothing is the truth rather than a failure.
    return m_xmqServer ? m_xmqServer->describeExtensions() : vector<ExtensionHost::Description>{};
}

ExtensionHost::Report ServerController::switchExtension(const string& name, const bool on)
{
    const scoped_lock lock(m_mutex);

    if (!m_xmqServer)
    {
        throw Exception("The MQTT server is not running, so there are no extensions to switch");
    }
    return m_xmqServer->switchExtension(name, on);
}

ExtensionHost::Report ServerController::addExtensionInstance(const string& name, const string& instance,
                                                              const string& displayName)
{
    const scoped_lock lock(m_mutex);

    if (!m_xmqServer)
    {
        throw Exception("The MQTT server is not running, so there are no extensions to add to");
    }
    return m_xmqServer->addExtensionInstance(name, instance, displayName);
}

ExtensionHost::Report ServerController::renameExtensionInstance(const string& name, const string& instance,
                                                               const string& displayName)
{
    const scoped_lock lock(m_mutex);
    if (!m_xmqServer)
    {
        throw Exception("The MQTT server is not running, so there are no extensions to rename");
    }
    return m_xmqServer->renameExtensionInstance(name, instance, displayName);
}

ExtensionHost::Report ServerController::removeExtensionInstance(const string& name, const string& instance)
{
    const scoped_lock lock(m_mutex);
    if (!m_xmqServer)
    {
        throw Exception("The MQTT server is not running, so there are no extensions to remove");
    }
    return m_xmqServer->removeExtensionInstance(name, instance);
}

ExtensionHost::Report ServerController::switchExtensionEnabled(const string& name, const bool on)
{
    const scoped_lock lock(m_mutex);
    if (!m_xmqServer)
    {
        throw Exception("The MQTT server is not running, so there are no extensions to switch");
    }
    return m_xmqServer->switchExtensionEnabled(name, on);
}

ExtensionHost::Report ServerController::setConfigurationEnabled(const string& identity, const bool on)
{
    const scoped_lock lock(m_mutex);
    if (!m_xmqServer)
    {
        throw Exception("The MQTT server is not running, so there are no configurations to switch");
    }
    return m_xmqServer->setConfigurationEnabled(identity, on);
}

ExtensionHost::Report ServerController::setExtensionSettings(const string& name, const map<string, string>& settings)
{
    const scoped_lock lock(m_mutex);

    if (!m_xmqServer)
    {
        throw Exception("The MQTT server is not running, so there are no extensions to configure");
    }
    return m_xmqServer->setExtensionSettings(name, settings);
}

void ServerController::pauseMqtt()
{
    const scoped_lock lock(m_mutex);
    m_mqttPaused.store(true, std::memory_order_release);
    if (m_history)
    {
        m_history->setPaused(true);
    }
    if (m_xmqServer)
    {
        m_xmqServer->pauseMqtt();
    }
}

void ServerController::resumeMqtt()
{
    const scoped_lock lock(m_mutex);
    m_mqttPaused.store(false, std::memory_order_release);
    if (m_xmqServer)
    {
        m_xmqServer->resumeMqtt();
    }
    if (m_history)
    {
        m_history->setPaused(false);
    }
}

bool ServerController::isMqttPaused() const
{
    return m_mqttPaused.load(std::memory_order_acquire);
}

bool ServerController::reloadConfiguration(std::string& reason)
{
    const bool wasServing = isServing();
    const bool wasPaused = m_mqttPaused.load(std::memory_order_acquire);
    if (wasServing)
    {
        stopServing();
    }
    try
    {
        m_settings->loadConfiguration(m_settings->configurationPath());
    }
    catch (const Exception& e)
    {
        reason = e.message().c_str();
        if (wasServing)
        {
            string restartReason;
            if (!startServing(restartReason))
            {
                reason += "; restart after failed reload also failed: " + restartReason;
            }
            else if (wasPaused && m_xmqServer)
            {
                m_xmqServer->pauseMqtt();
            }
        }
        return false;
    }
    catch (const std::exception& e)
    {
        reason = e.what();
        if (wasServing)
        {
            string restartReason;
            if (!startServing(restartReason))
            {
                reason += "; restart after failed reload also failed: " + restartReason;
            }
            else if (wasPaused && m_xmqServer)
            {
                m_xmqServer->pauseMqtt();
            }
        }
        return false;
    }

    string ignored;
    applyPrometheusSettings(ignored);
    applyOtlpSettings(ignored);
    applyHistorySettings(ignored);
    applyAlertsSettings();

    if (wasServing)
    {
        if (!startServing(reason))
        {
            return false;
        }
        if (wasPaused && m_xmqServer)
        {
            m_xmqServer->pauseMqtt();
        }
    }
    return true;
}

void ServerController::restoreClusterBackup(const std::string_view archiveBytes, const std::string& dataMode,
                                            std::string& message)
{
    const auto settings = m_settings;
    if (!settings)
    {
        throw Exception("The node settings are not available.");
    }
    const std::lock_guard maintenance(m_maintenanceMutex);
    const auto          server = getServer();
    if (!server)
    {
        throw Exception("A cluster restore requires the MQTT server to be running.");
    }
    const auto cluster = server->getCluster();
    const auto redis = server->getRedisStorage();
    if (!cluster || !redis)
    {
        throw Exception("A cluster restore requires the cluster link manager and shared Redis storage.");
    }

    const auto info = inspectBackupArchive(archiveBytes);
    if (!info.isCluster)
    {
        throw Exception("The archive is not a cluster backup; restore a standalone backup into a standalone node.");
    }
    const auto clusterId = redis->storageIdentity(true);
    if (info.clusterId != clusterId)
    {
        throw Exception("The backup belongs to another cluster (" +
                        (info.clusterId.empty() ? string("no cluster id") : info.clusterId) +
                        "); restore a backup of another cluster offline.");
    }

    const auto topology = readClusterTopology(*cluster);
    requireClusterMembersAlive(topology, "restore");
    if (info.nodes.size() != topology.members.size())
    {
        throw Exception("The cluster backup has local artefacts for " + to_string(info.nodes.size()) +
                        " node(s), the cluster has " + to_string(topology.members.size()) +
                        "; restore it offline.");
    }
    map<string, string> archiveNodes;
    for (const auto& [nodeId, nodeName]: info.nodes)
    {
        archiveNodes[nodeId] = nodeName;
    }
    for (const auto& member: topology.members)
    {
        const auto found = archiveNodes.find(member.m_nodeId);
        if (found == archiveNodes.end() || found->second != member.m_name)
        {
            throw Exception("The cluster backup topology does not match the running cluster (node '" +
                            member.m_name + "', " + member.m_nodeId + "); restore it offline.");
        }
    }

    const bool               wasPaused = m_mqttPaused.load(std::memory_order_acquire);
    bool                     localPaused = false;
    bool                     localRestarted = false;
    std::vector<std::string> pausedPeers;
    const auto               localName = server->getNodeName();
    const auto               localNodeId = cluster->nodeId();

    const auto resumePeers = [&]() noexcept
    {
        if (const auto currentServer = getServer(); currentServer != nullptr)
        {
            if (const auto currentCluster = currentServer->getCluster())
            {
                for (const auto& name: pausedPeers)
                {
                    try
                    {
                        (void) currentCluster->sendMaintenanceRequest(name, "resume", {},
                                                                      std::chrono::seconds(5));
                    }
                    catch (...)
                    {
                    }
                }
            }
        }
        pausedPeers.clear();
    };

    std::string peersThatFailedToResume;
    try
    {
        if (!wasPaused)
        {
            localPaused = true;
            pauseMqtt();
        }
        constexpr auto pauseTimeout = std::chrono::seconds(300);
        for (const auto& member: topology.members)
        {
            if (member.m_name == localName)
            {
                continue;
            }
            pausedPeers.push_back(member.m_name);
            const auto reply = cluster->sendMaintenanceRequest(member.m_name, "pause", {}, pauseTimeout);
            if (!reply.success)
            {
                throw Exception("Can't pause cluster node '" + member.m_name + "' for restore: " + reply.error);
            }
            if (!reply.nodeId.empty() && reply.nodeId != member.m_nodeId)
            {
                throw Exception("Cluster node '" + member.m_name + "' answered as node " + reply.nodeId +
                                " instead of " + member.m_nodeId + "; restore aborted.");
            }
        }
        verifyClusterTopology(*cluster, topology, "the restore pause barrier");

        restoreClusterSharedState(*settings, archiveBytes, dataMode);

        for (const auto& member: topology.members)
        {
            if (member.m_name == localName)
            {
                continue;
            }
            const auto bundle = clusterNodeBundle(archiveBytes, member.m_nodeId);
            const auto reply = cluster->sendMaintenanceRequest(member.m_name, "restore_local", bundle,
                                                               std::chrono::seconds(30));
            if (!reply.success)
            {
                throw Exception("Node '" + member.m_name + "' refused its local restore: " + reply.error);
            }
        }

        const auto localBundle = clusterNodeBundle(archiveBytes, localNodeId);
        restoreLocalNodeArtefacts(*settings, localBundle);

        // Recreate the local broker with the restored configuration; the new server restores the
        // restored shared state and places this node back in the cluster while keeping MQTT paused.
        stopServing();
        localRestarted = true;
        settings->loadConfiguration(settings->configurationPath());
        string ignored;
        applyPrometheusSettings(ignored);
        applyOtlpSettings(ignored);
        applyHistorySettings(ignored);
        applyAlertsSettings();
        string startReason;
        if (!startServing(startReason))
        {
            throw Exception("Cluster backup restored, but MQTT did not restart: " + startReason);
        }

        // Wait until every restored member has rejoined and is linked again.
        const auto deadline = chrono::steady_clock::now() + chrono::seconds(60);
        bool       rejoinComplete = false;
        while (chrono::steady_clock::now() < deadline)
        {
            const auto currentServer = getServer();
            if (!currentServer)
            {
                this_thread::sleep_for(chrono::milliseconds(100));
                continue;
            }
            const auto currentCluster = currentServer->getCluster();
            auto* coordinator = currentCluster ? currentCluster->coordinator() : nullptr;
            if (!currentCluster || coordinator == nullptr || !coordinator->isParticipating())
            {
                this_thread::sleep_for(chrono::milliseconds(100));
                continue;
            }
            try
            {
                const auto members = coordinator->members();
                bool       complete = members.size() == topology.members.size();
                for (const auto& expected: topology.members)
                {
                    const auto member = ranges::find_if(members, [&expected](const auto& candidate)
                                                        {
                                                            return candidate.m_nodeId == expected.m_nodeId &&
                                                                   candidate.m_name == expected.m_name;
                                                        });
                    if (member == members.end() || !member->m_alive)
                    {
                        complete = false;
                        break;
                    }
                    if (expected.m_name != localName &&
                        currentCluster->getConnectedNodeCount(expected.m_name) == 0)
                    {
                        complete = false;
                        break;
                    }
                }
                if (complete)
                {
                    rejoinComplete = true;
                    break;
                }
            }
            catch (const Exception&)
            {
            }
            this_thread::sleep_for(chrono::milliseconds(100));
        }
        if (!rejoinComplete)
        {
            throw Exception("Cluster backup restored, but the nodes did not rejoin within 60 s.");
        }

        const auto newServer = getServer();
        const auto newCluster = newServer ? newServer->getCluster() : nullptr;
        if (!newCluster)
        {
            throw Exception("Cluster backup restored, but the cluster links did not come back.");
        }
        for (const auto& member: topology.members)
        {
            if (member.m_name == localName)
            {
                continue;
            }
            try
            {
                const auto reply = newCluster->sendMaintenanceRequest(member.m_name, "resume", {},
                                                                      std::chrono::seconds(30));
                if (!reply.success)
                {
                    peersThatFailedToResume += (peersThatFailedToResume.empty() ? "" : ", ") +
                                               member.m_name + " (" + reply.error + ")";
                }
            }
            catch (const Exception& error)
            {
                peersThatFailedToResume += (peersThatFailedToResume.empty() ? "" : ", ") +
                                           member.m_name + " (" + error.message() + ")";
            }
        }
        pausedPeers.clear();
        if (!wasPaused)
        {
            resumeMqtt();
            localPaused = false;
        }
        message = "Cluster backup restored (data mode: " + dataMode + ").";
        if (!peersThatFailedToResume.empty())
        {
            message += " Some nodes did not resume: " + peersThatFailedToResume + ".";
        }
    }
    catch (...)
    {
        resumePeers();
        if (!localRestarted && localPaused)
        {
            try
            {
                resumeMqtt();
            }
            catch (...)
            {
            }
        }
        throw;
    }
}

void ServerController::restoreBackup(const std::string_view archiveBytes, const std::string& dataMode,
                                     std::string& message)
{
    const auto settings = m_settings;
    if (!settings)
    {
        throw Exception("The node settings are not available.");
    }
    const bool clusterEnabled = !settings->m_cluster.m_enabled.isNull() &&
                                settings->m_cluster.m_enabled.asBool();
    if (clusterEnabled)
    {
        restoreClusterBackup(archiveBytes, dataMode, message);
        return;
    }
    const std::lock_guard maintenance(m_maintenanceMutex);
    const bool wasServing = isServing();
    const bool wasPaused = m_mqttPaused.load(std::memory_order_acquire);
    if (wasServing)
    {
        stopServing();
    }
    if (m_history)
    {
        m_history->setPaused(true);
    }
    try
    {
        restoreBackupToCurrentNode(*settings, archiveBytes, dataMode);
        settings->loadConfiguration(settings->configurationPath());
        string ignored;
        applyPrometheusSettings(ignored);
        applyOtlpSettings(ignored);
        applyHistorySettings(ignored);
        applyAlertsSettings();
        if (m_history)
        {
            m_history->setPaused(false);
        }
        if (wasServing)
        {
            string reason;
            if (!startServing(reason))
            {
                throw Exception("Backup restored, but MQTT did not restart: " + reason);
            }
            if (wasPaused)
            {
                pauseMqtt();
            }
        }
        message = "Backup restored (data mode: " + dataMode + ").";
    }
    catch (...)
    {
        if (m_history)
        {
            m_history->setPaused(false);
        }
        try
        {
            if (wasServing && !isServing())
            {
                settings->loadConfiguration(settings->configurationPath());
                string restartReason;
                if (startServing(restartReason) && wasPaused)
                {
                    pauseMqtt();
                }
            }
        }
        catch (...)
        {
        }
        throw;
    }
}

bool ServerController::startServing(string& reason, const std::optional<bool> cleanStart)
{
    const scoped_lock lock(m_mutex);

    if (m_xmqServer)
    {
        return true;
    }

    try
    {
        m_xmqServer = make_unique<Server>(m_settings, m_logEngine, sptk::LogPriority::Info, cleanStart, m_trace.get());
        installMaintenanceHandler(*m_xmqServer);
        if (m_mqttPaused.load(std::memory_order_acquire))
        {
            m_xmqServer->pauseMqtt();
        }

        // From here a scan is expected to complete every second, and the service watchdog holds the
        // broker to it. Set after the server exists, so the first expectation cannot outlive it.
        ServiceHeartbeat::expected(true);
        if (SystemdNotifier::available())
        {
            SystemdNotifier::status("MQTT broker is serving");
        }

        // The configuration just ran, so it is the one a later start may fall back to. Written
        // after the server is up rather than before: a configuration that failed to start must
        // never replace the copy that worked.
        if (const auto error = m_settings->keepLastGoodConfiguration(); !error.empty())
        {
            m_xmqServer->logMessage(LogSubject::ServerEvents, LogPriority::Error,
                                    std::string("Cannot keep the last good configuration: ") + error.c_str() + ".");
        }
        return true;
    }
    catch (const exception& exception)
    {
        reason = exception.what();
    }

    // A server that threw partway through construction owns nothing that should linger.
    m_xmqServer.reset();

    if (m_settings->m_persistence.m_ack_after_store.asBool())
    {
        reason += " Reliable storage mode forbids fallback to a previous MQTT configuration.";
        return false;
    }

    // Recover within this process: the web listener and administrator session stay available.
    // Try the last-good role once; a failed recovery leaves MQTT stopped and reports both errors.
    try
    {
        if (const auto rollback = m_settings->rollbackPendingAccept(reason); rollback.empty())
        {
            m_settings->loadConfiguration(m_settings->configurationPath());
            // Deliberately without the caller's clean-start answer: the recovery is trying to keep
            // what is stored, and a second wipe would turn one bad start into data loss.
            m_xmqServer = make_unique<Server>(m_settings, m_logEngine, sptk::LogPriority::Info, std::nullopt, m_trace.get());
            installMaintenanceHandler(*m_xmqServer);
            reason += " Previous MQTT configuration restored.";
        }
    }
    catch (const exception& recovery)
    {
        m_xmqServer.reset();
        reason += " Recovery failed: " + string(recovery.what());
    }
    return false;
}

void ServerController::stopServing(const std::optional<bool> cleanState)
{
    unique_ptr<Server> stopping;

    // Before the server goes: with no scan to wait on, the watchdog must stop expecting one, or it
    // would read the silence of a broker stopped on purpose as a hang and restart the process.
    ServiceHeartbeat::expected(false);
    if (SystemdNotifier::available())
    {
        SystemdNotifier::status("MQTT broker stopped; the configuration interface is up");
    }

    {
        const scoped_lock lock(m_mutex);
        stopping.swap(m_xmqServer);
    }

    if (stopping)
    {
        stopping->stop();

        if (cleanState && *cleanState)
        {
            // After the threads are joined: a session still running would write its state back, and
            // the clear would be undone by the last thing the broker did. Before the server is
            // destroyed, because the storage goes with it.
            stopping->stopServer();
            stopping->clearStoredState();
        }
        // Destroyed outside the lock: teardown joins the server's threads, and one of them may be
        // in a control-API call that wants the very lock held here.
        stopping.reset();
    }
}

bool ServerController::moveControlService(const uint16_t port, string& reason)
{
    if (!m_controlServiceListener)
    {
        reason = "The configuration interface is not running.";
        return false;
    }

    try
    {
        // Only when the socket actually moved. This is asked for after every change to the
        // accounts, most of which move nothing, and a line saying so each time would bury the
        // one time it matters.
        if (const auto bindAddress = controlServiceAddress();
            m_controlServiceListener->bindTo(bindAddress, port))
        {
            const Logger logger(*m_logEngine, "[Service] ");
            logger.info(format("Web GUI is now listening on {}:{}.", bindAddress.c_str(), port));
        }
        return true;
    }
    catch (const Exception& exception)
    {
        reason = exception.what();
        const Logger logger(*m_logEngine, "[Service] ");
        logger.error(format("Web GUI could not move to port {}: {}.", port, reason));
        return false;
    }
}

bool ServerController::updateControlServiceKeys(const filesystem::path& certificateFile,
                                                const filesystem::path& privateKeyFile, string& reason)
{
    if (!m_controlServiceListener)
    {
        reason = "The configuration interface is not running.";
        return false;
    }

    const Logger logger(*m_logEngine, "[Service] ");
    try
    {
        m_controlServiceListener->useKeys(make_shared<SSLKeys>(privateKeyFile, certificateFile));

        // Logged with its fingerprint for the same reason it is logged at startup: it is what an
        // administrator checks the browser's warning against.
        logger.info("Web GUI certificate replaced: " + SelfSignedCertificate::describe(certificateFile) + ".");
        return true;
    }
    catch (const Exception& exception)
    {
        reason = exception.what();
        logger.error("Web GUI kept its previous certificate: " + reason + ".");
        return false;
    }
}

bool ServerController::setControlServiceEncrypted(const bool encrypted, string& reason)
{
    if (!m_controlServiceListener)
    {
        reason = "The configuration interface is not running.";
        return false;
    }

    const Logger logger(*m_logEngine, "[Service] ");
    try
    {
        shared_ptr<SSLKeys> sslKeys;
        if (encrypted)
        {
            // The same preparation the process does at startup, so an interface that has never
            // been encrypted does not need a certificate installed first: one is issued to itself.
            sslKeys = webServiceKeys(logger);
            if (!sslKeys)
            {
                // webServiceKeys() falls back to plain HTTP and says why in the log. That is the
                // right answer while starting up, where being unreachable is worse; here it is
                // not, because the interface is already up and serving.
                throw Exception("A certificate for the interface could not be prepared. The log "
                    "says what went wrong with it.");
            }
        }

        m_controlServiceListener->serveEncrypted(sslKeys);
        logger.info("Web GUI is now served over " + String(encrypted ? "https" : "http") + ".");
        return true;
    }
    catch (const Exception& exception)
    {
        reason = exception.what();
        logger.error("Web GUI kept its previous scheme: " + reason + ".");
        return false;
    }
}

bool ServerController::setControlServiceWhitelist(const std::string& whitelist, string& reason)
{
    if (!m_controlServiceListener)
    {
        reason = "The configuration interface is not running.";
        return false;
    }

    try
    {
        m_controlServiceListener->setWhitelist(whitelist);
        return true;
    }
    catch (const std::exception& exception)
    {
        reason = exception.what();
        return false;
    }
}

bool ServerController::isServing() const
{
    const scoped_lock lock(m_mutex);
    return m_xmqServer != nullptr;
}

Server* ServerController::getServer() const
{
    const scoped_lock lock(m_mutex);
    return m_xmqServer.get();
}

const shared_ptr<Settings>& ServerController::getSettings() const
{
    return m_settings;
}

bool ServerController::isStopped(const std::chrono::milliseconds sleepInterval)
{
    OSService::processNodeActions(*this);
    // This decides whether the process keeps running, which is not the same question as whether
    // MQTT is being served. With the interface listening, a stopped server is a state the process
    // sits in - waiting for someone to press Start - rather than a reason to exit.
    if (m_controlServiceListener)
    {
        if (const auto server = getServer())
        {
            if (!server->isStopped(sleepInterval))
            {
                return false;
            }
            // It stopped on its own. Reap it so the state is honestly "stopped" and Start can be
            // pressed again, rather than taking the whole process down with it.
            stopServing();
        }
        else
        {
            this_thread::sleep_for(sleepInterval);
        }
        return false;
    }

    // No interface to keep the process alive for.
    const auto server = getServer();
    if (!server)
    {
        return true;
    }

    return server->isStopped(sleepInterval);
}

void ServerController::stopService()
{
    // Stop rotation before the log engine is released with the controller.
    if (m_logRotationEvent)
    {
        m_logRotationEvent->cancel();
        m_logRotationEvent.reset();
    }

    // The process is going away, so the interface goes too - unlike stopServing(), which keeps it.
    stopServing();
    m_controlServiceListener.reset();

    {
        const scoped_lock lock(m_prometheusMutex);
        if (m_prometheusExporter)
        {
            m_prometheusExporter->stop();
            m_prometheusExporter.reset();
        }
    }

    if (m_otlpExporter)
    {
        m_otlpExporter->apply(OtlpConfig {});
    }

    // Keep the existing engine while shutting down. Retiring a configuration can reset the
    // settings to defaults; reopening here then targets the installation's log directory,
    // not the file this process opened. Besides being unnecessary, that can throw during
    // cleanup and terminate a process that otherwise stopped successfully.
}
