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
#include "service/CNodeSettings.h"
#include <atomic>
#include <functional>

#include "base/xmq.h"

#include "BridgeManager.h"
#include "ListenerManager.h"
#include "LogSubject.h"
#include "LogSubjectPriorities.h"
#include "UserManager.h"
#include "service/CInitialSetup.h"
#include "service/CAudit.h"
#include "service/CSparkplug.h"
#include "service/CMqttAddons.h"
#include "service/CHistorySettings.h"
#include "service/CAlerts.h"
#include "service/CPrometheusSettings.h"
#include "service/COtlpSettings.h"
#include "service/CStartupSettings.h"
#include "service/CServerConfiguration.h"
#include <sptk5/cdatabase>
#include <sptk5/cutils>

namespace xmq {

class ClusterStore;

class XMQ_EXPORT Settings final : public CServerConfiguration
{
    friend class Server;

public:
    /**
     * @brief Constructor.
     */
    Settings();

    /**
     * @brief Destructor.
     */
    ~Settings() override = default;

    /// The node's alert rules. Kept only in the node's row in the configuration database
    /// (`xmq_node.alerts_json`); the configuration file never carries them.
    CAlerts m_alerts;

    void loadConfiguration(const sptk::Buffer& config);
    void loadConfiguration(const std::filesystem::path& configurationFile,
                           const std::filesystem::path& usersFile = {});

    /**
     * @brief The full configuration as JSON, with passwords and URI credentials masked.
     *
     * What a diagnostic archive carries: the settings this node runs with, in the complete
     * shape regardless of whether the file or the database row holds them, with every secret
     * replaced before it leaves the process.
     */
    [[nodiscard]] std::string redactedConfigurationJson() const;

    /**
     * @brief The full configuration as JSON, secrets included.
     *
     * What a backup carries: the settings this node runs with in the complete shape, regardless of
     * whether the file or its row in the configuration database holds them. Alerts are not part of
     * the configuration file shape and are stored in the configuration database dump instead.
     */
    [[nodiscard]] std::string fullConfigurationJson() const;

    /**
     * @brief Load a configuration from the last good copy, keeping the path it will be saved to.
     *
     * Used by the start when the configured file cannot be read: the broker runs on the copy it
     * last started successfully with, and a save repairs the configured file rather than the copy.
     *
     * @param configurationFile Path the configuration belongs at, broken or not.
     * @param lastGoodFile      The copy to read.
     * @param usersFile         Users file, or empty for the one beside the configuration.
     */
    void loadConfigurationFrom(const std::filesystem::path& configurationFile,
                               const std::filesystem::path& lastGoodFile,
                               const std::filesystem::path& usersFile = {});

    /**
     * @brief Why the last start fell back to the last good copy, or empty when it did not.
     *
     * Kept until the log engine is up, so the start can report it in the log as well as on the
     * terminal - the configuration is loaded before there is anywhere else to write it.
     */
    [[nodiscard]] sptk::String startupWarning() const;

    void              setLogPriority(sptk::LogPriority logPriority);
    sptk::LogPriority getLogPriority() const;

    void setLogSubjectPriority(LogSubject messageSubject, sptk::LogPriority messagePriority);
    void setLogSubjectsPriority(std::initializer_list<LogSubject> messageSubjects, sptk::LogPriority priority);
    void setLogSubjectsPriority(const std::vector<LogSubject>& messageSubjects, sptk::LogPriority messagePriority);

    /**
     * @brief Check if the log subject is enabled for the message priority.
     * @param messageSubject    Message subject.
     * @param messagePriority   Message priority.
     * @return true if the log subject is enabled.
     */
    [[nodiscard]] bool logSubjectEnabled(LogSubject messageSubject, sptk::LogPriority messagePriority) const;

    [[maybe_unused]] bool changed() const
    {
        const sptk::ReadLock lock(m_mutex);
        return m_changed;
    }
    /// Path of the configuration file this was loaded from; empty when it came from a buffer.
    [[nodiscard]] std::filesystem::path configurationPath() const
    {
        const sptk::ReadLock lock(m_mutex);
        return m_configurationPath;
    }


    UserManager& userManager()
    {
        return m_userManager;
    }

    /// Management interface authentication settings (local, JWT/OIDC or LDAP).
    [[nodiscard]] CManagementAuth managementAuth() const;

    void setAccountDatabaseUri(const std::string& uri);
    [[nodiscard]] CNodeSettings nodeSettings(bool hideSecrets = true) const;
    /// Writes only the editable node fields, returning a rollback for SQL and configuration.
    std::function<void()> saveNodeSettings(const CNodeSettings& values);
    std::pair<bool, sptk::String> nodeSettingsStatus() const;
    void nodeSettingsStatus(bool pending, const sptk::String& message);

    /// The Prometheus endpoint as the interface edits it, with the defaults filled in.
    [[nodiscard]] CPrometheusSettings prometheusSettings() const;

    /// Stores the endpoint's settings and writes them to the configuration file.
    void setPrometheusSettings(const CPrometheusSettings& values);

    /// The OpenTelemetry export as the interface edits it, with the defaults filled in.
    /// @param hideSecrets  True (the default) replaces a stored password with the mask; false
    ///                     keeps the stored password for an internal rollback.
    [[nodiscard]] COtlpSettings otlpSettings(bool hideSecrets = true) const;

    /// Stores the export's settings and writes them to the configuration file.
    void setOtlpSettings(const COtlpSettings& values);

    /// Refuses OTLP values the exporter cannot use; throws invalid_argument naming the key.
    static void validateOtlpSettings(const COtlp& otlp);
    static void validateOtlpSettings(const COtlpSettings& otlp);

    /// The audit log settings as the interface edits them, with defaults filled in.
    [[nodiscard]] CAudit auditSettings() const;

    /// Stores the audit log settings and writes them to the configuration file.
    void setAuditSettings(const CAudit& values);

    /**
     * @brief Whether administrative actions are written to the audit log.
     */
    [[nodiscard]] bool auditEnabled() const;

    /**
     * @brief The number of daily audit archives to keep; zero keeps all of them.
     */
    [[nodiscard]] int auditKeepDays() const;

    /**
     * @brief The configured audit log file path, resolved like the broker log path.
     */
    [[nodiscard]] std::filesystem::path auditFilePath() const;

    /**
     * @brief Resolve an audit log path: a bare name belongs in the logs directory.
     * @param configured        Path from the configuration; empty selects audit.log.
     * @return the resolved path.
     */
    [[nodiscard]] static std::filesystem::path resolveAuditPath(const std::string& configured);

    /// The Sparkplug Aware settings as the interface edits them, with defaults filled in.
    [[nodiscard]] CSparkplug sparkplugSettings() const;

    /// Stores the Sparkplug Aware settings and writes them to the configuration file.
    void setSparkplugSettings(const CSparkplug& values);

    /// Refuses a Sparkplug namespace the broker cannot use; throws invalid_argument naming the key.
    static void validateSparkplugSettings(const CSparkplug& sparkplug);

    /// The MQTT add-ons settings as the interface edits them, with defaults filled in.
    [[nodiscard]] CMqttAddons mqttAddonsSettings() const;

    /// Stores the MQTT add-ons settings and writes them to the configuration file.
    void setMqttAddonsSettings(const CMqttAddons& values);

    /// Validates MQTT add-ons settings; throws invalid_argument naming the offending key.
    static void validateMqttAddonsSettings(const CMqttAddons& values);

    /// The metric history settings as the interface edits them, with the defaults filled in.
    [[nodiscard]] CHistorySettings historySettings() const;

    /// Stores the history settings and writes them to the configuration file.
    void setHistorySettings(const CHistorySettings& values);

    /// The alert rules as the interface edits them, with the defaults filled in.
    [[nodiscard]] CAlerts alertsSettings() const;

    /// Stores the alert rules in the node's row in the configuration database.
    void setAlertsSettings(const CAlerts& values);

    /**
     * @brief Validate the alert rules before they are stored.
     * @param alerts        The rules to check.
     */
    static void validateAlertsSettings(const CAlerts& alerts);

    uint64_t     bridgeControl(const std::string& action, const CBridge& bridge);
    uint64_t     listenerControl(const std::string& action, const CListener& listener);
    CPersistence persistenceControl(const std::string& action, const CPersistence& persistence);
    /// Refuses durable persistence on a non-Redis storage URI; throws invalid_argument.
    static void validateDurablePersistence(const CPersistence& persistence);
    CSSLKeys     sslKeysControl(const std::string& action, const CSSLKeys& sslKeys);

    /**
     * @brief The revision of the global ssl_keys, bumped on every write.
     *
     * The server's certificate identity policy cache is built from the settings once; anything
     * that writes them directly - a control-API save does, a unit test does - bumps this, and the
     * cache is rebuilt on the next read instead of serving a stale policy. Atomic because the
     * control API bumps it under the settings write lock while a CONNECT handler reads it without
     * taking that lock.
     */
    [[nodiscard]] uint64_t sslKeysRevision() const
    {
        return m_sslKeysRevision.load(std::memory_order_relaxed);
    }

    void         limitsControl(const std::string& action, CServerLimits& serverLimits, CQueueLimits& queueLimits);
    void         loggingControl(const std::string& action, CLogging& logging);
    CWebService  serviceControl(const std::string& action, const CWebService& webService);

    /**
     * @brief The address other machines reach this node at.
     *
     * Taken from the node's own cluster entry, which is the one place the configuration records
     * how this server is reached rather than how it listens. It is what a certificate issued here
     * has to be made out to: a certificate naming a host nobody connects by proves nothing to the
     * node that connects by another.
     *
     * @return the address, or this machine's own name when the configuration records none.
     */
    [[nodiscard]] sptk::String nodeHostName() const;

    /**
     * @brief Where this node's own certificate and key live.
     *
     * One pair for the whole server: it is what this node is, and a node has one identity. The
     * configuration interface and the MQTT+SSL listeners both start out pointed at it, and either
     * can be pointed elsewhere afterwards.
     *
     * @return the certificate path and the private key path.
     */
    [[nodiscard]] static std::pair<std::filesystem::path, std::filesystem::path> nodeKeyFiles();

    /**
     * @brief Where the certificates of the nodes this one trusts are kept, one file each.
     * @return the directory, which need not exist.
     */
    [[nodiscard]] static std::filesystem::path peerCertificatesDirectory();

    /**
     * @brief The trusted peers, gathered into the single file OpenSSL is given.
     *
     * Rebuilt from the directory rather than edited: a bundle assembled every time cannot drift
     * from the certificates it is supposed to contain. Its name follows its content, so a change
     * of the trusted peers is a new file - and a new SSL context - at once.
     *
     * @return the bundle path, or empty when no peer is trusted.
     */
    [[nodiscard]] static std::filesystem::path buildPeerCertificateBundle();

    /// Prefer the named peer certificate: self-signed peers on one host can share a subject.
    [[nodiscard]] static std::filesystem::path peerCertificateAuthority(const sptk::String& peerName);

    /**
     * @brief The installed configuration template, which a new configuration is built from.
     *
     * Beside the configuration file it is a template for, and written by the installer rather
     * than by the server: it is what the settings looked like before anyone edited them.
     */
    [[nodiscard]] static std::filesystem::path configurationTemplatePath();

    /**
     * @brief The values a configuration built from the template would start with.
     *
     * Read from the template rather than from the running configuration: this is what the setup
     * screen offers, and offering the values already in use would defeat the point of it.
     *
     * @param templateFile      Template to read; the installed one by default.
     * @return the settings the setup screen asks about.
     * @throws sptk::Exception when the template is missing or does not parse.
     */
    [[nodiscard]] CInitialSetup initialSetup(const std::filesystem::path& templateFile = configurationTemplatePath()) const;

    /**
     * @brief Replace the whole configuration with the template, adjusted by the given settings.
     *
     * Everything the setup screen does not ask about goes back to its template value, so this
     * discards bridges, listeners, limits, and logging settings alike.
     *
     * The accounts go with them: what is left is the 'admin' account, with the password given,
     * and the account cluster peers connect as. Nobody is locked out by that, because the
     * password is part of what is being applied.
     *
     * @param setup             Administrator password, node name, ports, and optional Redis address.
     * @param templateFile      Template to build from; the installed one by default.
     * @throws sptk::Exception when the settings are not usable, or the template is missing.
     */
    void applyInitialSetup(const CInitialSetup& setup,
                           const std::filesystem::path& templateFile = configurationTemplatePath());

    /**
     * @brief The account name the interface is administered through.
     */
    [[nodiscard]] static const char* administratorUsername();

    /**
     * @brief Whether the administrator account has a password yet.
     *
     * A server installed and never set up has none. Until one is set the interface is bound to
     * the loopback address and admits the administrator without a password, so that whoever
     * installed the server can set one; everything else about the account is refused, including
     * every MQTT listener. Setting the password through the setup page is what ends that state.
     */
    /**
     * @brief Whether events of this subject reach observer extensions.
     *
     * A subject the configuration does not mention keeps its default, and the defaults are not all
     * the same: connect, disconnect, subscribe and unsubscribe happen once per session or per
     * subscription and are on, while publish and ack happen per message and are off. Raising an
     * event costs the thread that raised it three string copies into a bounded queue - nothing once
     * per session, and the broker's hottest path once per message. An installation that wants them
     * says so and accepts the cost.
     */
    [[nodiscard]] bool eventEnabled(LogSubject subject) const;

    [[nodiscard]] bool administratorPasswordSet() const;

    /**
     * @brief Write a starting configuration to this path, when there is not one there already.
     *
     * Created rather than refused. The configuration interface is how a server is configured, and
     * a missing configuration file is precisely the moment someone needs it: refusing to start
     * leaves them writing JSON by hand to reach the page that exists to save them from that.
     *
     * The content is taken from a template beside the requested file, then from the installed
     * template, and failing both from built-in defaults - which serve the interface on port 18883
     * and MQTT on 1883 and 8883, with persistence off.
     *
     * @param configurationFile Path to create.
     * @param fallbackTemplate  Template to use when there is none beside the file; the installed
     *                          one by default.
     * @return what the configuration was made from, or empty when the file was already there.
     */
    static sptk::String createConfiguration(const std::filesystem::path& configurationFile,
                                            const std::filesystem::path& fallbackTemplate = configurationTemplatePath());

    /**
     * @brief Check a configuration file without starting anything or changing it.
     *
     * The file is read and validated as a start would validate it - syntax, field types, values
     * that have a range - but no database is opened, no account is touched and the file is not
     * rewritten. What a start would only warn about is returned as warnings.
     *
     * @param configurationFile File to check.
     * @param warnings          Receives what is usable but probably not what was meant.
     * @param problems          Receives the TLS material problems, one line per file and kind.
     *                          They are fatal - a port configured for a certificate that cannot
     *                          be loaded does not open - but they are not field values that
     *                          throw, so they cannot ride @p warnings, which a start accepts.
     * @return empty when the file is usable, or what is wrong with it.
     */
    static sptk::String checkConfiguration(const std::filesystem::path& configurationFile,
                                           sptk::Strings& warnings,
                                           sptk::Strings* problems = nullptr);

    /**
     * @brief Where the last successfully started configuration is kept.
     */
    [[nodiscard]] static std::filesystem::path lastGoodConfigurationPath(
        const std::filesystem::path& configurationFile);

    /// Move xmq to xmq1 and create xmq2..xmqN with ports offset by index - 1.
    /// Existing configurations are skipped; the first move requires a stopped source.
    /// On failure, rolls back only changes made by this batch.
    static sptk::String cloneNodes(const std::filesystem::path& sourceFile, unsigned count);

    /// Create a standalone node in a new directory, with fresh identity and TLS keys.
    /// Never loads or registers the source node; shared SQL accounts remain shared.
    static sptk::String cloneNode(const std::filesystem::path& sourceFile,
                                 const std::filesystem::path& destinationFile,
                                 const CNodeSettings& node);

    /**
     * @brief Replace the configuration with a starting one, keeping the old file beside it.
     *
     * The way back from a configuration that will not start - a port already taken, a listener
     * bound to an address this host does not have - when the interface that would fix it is the
     * very thing that is not coming up. Run from the command line, so it works with nothing
     * running at all.
     *
     * The old file is renamed rather than removed: it is usually still wanted, if only to see
     * what was wrong with it. Accounts are left alone; they are in a file of their own and are
     * not what stops a server from starting.
     *
     * @param configurationFile Configuration to replace.
     * @param fallbackTemplate  Template to use when there is none beside the file; the installed
     *                          one by default.
     * @return what was done, for reporting.
     */
    /**
     * @brief Loads a configuration of either shape into a full configuration.
     *
     * A file holds either the whole configuration, or the StartupSettings form a node writes once
     * its row in a shared database holds the storage, the cluster switches, the limits and the
     * logging. The second has no queue_limits, no server_limits and no logging because the row does,
     * and a full load of it is refused for the elements it is right not to have - so anything that
     * reads a configuration file without going through Settings goes through this.
     */
    static void loadConfigurationShape(CServerConfiguration& target, const sptk::String& text);

    static sptk::String resetConfiguration(const std::filesystem::path& configurationFile,
                                           const std::filesystem::path& fallbackTemplate = configurationTemplatePath());

    /**
     * @brief Set an account's password from outside the configuration interface.
     *
     * The interface is normally where accounts are managed, but it cannot always be reached. A
     * server whose administrator has no password yet binds the interface to the loopback address
     * (see administratorPasswordSet()), which on a headless host means an SSH tunnel and inside a
     * container means nothing at all: the container's loopback is not the host's, so a published
     * port reaches no listener. That leaves the password needed to open the interface obtainable
     * only through the interface. This is the way out, and the way to install a server without a
     * person answering a page afterwards.
     *
     * Only the password changes; the account keeps its rights and everything else. Saving is what
     * the user manager already does when an account is modified.
     *
     * @param configurationFile Configuration to read, for where the accounts live.
     * @param usersFile         Users file, or empty for the one beside the configuration.
     * @param username          Account to change.
     * @param password          The new password, in plain text; it is stored as a token.
     * @return what was done, for reporting.
     * @throws sptk::Exception when there is no such account.
     */
    static sptk::String setAccountPassword(const std::filesystem::path& configurationFile,
                                           const std::filesystem::path& usersFile,
                                           const sptk::String& username,
                                           const sptk::String& password);

    /**
     * @brief Where the accounts are stored, as a phrase for a message.
     *
     * The database, when one is configured - a password never touches the users file then - and the
     * users file otherwise. Naming the wrong one sends an operator looking at a file that was never
     * written to.
     */
    [[nodiscard]] sptk::String accountsLocation() const;

    /**
     * @brief Re-reads the accounts from where they are stored.
     *
     * What SIGHUP does for accounts: a change made in the database by another node, or by a tool
     * that has no way to tell a running broker about it, is taken up without a restart. The
     * verification cache goes with it, so an account that has just been removed or given a new
     * password is answered for at the next CONNECT rather than after a restart.
     *
     * @return One line saying where they were read from.
     * @throws sptk::Exception when they cannot be read; the accounts already in memory stay.
     */
    sptk::String reloadAccounts();

private:
    mutable sptk::ReadWriteMutex  m_mutex;                ///< Mutex that protects access to member variables.
    bool                          m_changed {false};      ///< True if the configuration was changed.
    LogSubjectPriorities          m_logSubjectPriorities; ///< Log subject priorities.
    std::filesystem::path         m_configurationPath;    ///< Path to the configuration file.
    bool m_nodeSettingsPending {false};
    sptk::String m_nodeSettingsMessage;
    std::filesystem::path         m_usersPath;            ///< Path to the users file, when given explicitly.
    BridgeManager                 m_bridgeManager;        ///< Bridge manager.
    ListenerManager               m_listenerManager;      ///< Listener manager.
    UserManager                   m_userManager;          ///< Authentication and users.
    /// Whether the configuration file is the StartupSettings form - true once this node's row in a
    /// shared database holds the storage, the cluster switches, the limits and the logging.
    bool                          m_configurationInDatabase {false};

    /// Whether the accounts live in a database. Kept here rather than asked of the manager: the
    /// manager asks this while holding its own lock, and asking it back would deadlock on it.
    bool                          m_accountsInDatabase {false};
    /// The accounts database pool, kept so the cluster configuration reads through the same one,
    /// and why it could not be opened, if it could not.
    /// Pre-shared keys read from the shared table, by identity. Guarded by m_mutex, like the rest
    /// of the configuration: applyPskChanges() replaces entries, and a reload is what reads them.
    std::map<std::string, std::string> m_pskIdentities;
    /// Bumped on every write of the global ssl_keys, so the server's certificate identity policy
    /// cache - built once from the settings - can tell a changed policy from the one it holds.
    /// Atomic: written under the settings write lock, read by CONNECT handlers without it.
    std::atomic<uint64_t>              m_sslKeysRevision {0};
    /// Where applyPskChanges() reads from: the database's clock at the last read, less the window.
    int64_t                            m_pskCursor {0};
    std::shared_ptr<sptk::DatabaseConnectionPool> m_accountsPool;
    sptk::String                  m_accountsError;
    /// Why the shared configuration could not be read, when it could not. The server refuses to
    /// start with it; loading the configuration itself does not throw, because tools and tests read
    /// a configuration without starting anything from it.
    sptk::String                  m_clusterConfigurationError;
    /// What the start should report about the configuration before the log engine exists.
    sptk::String                  m_startupWarning;

    /**
     * @brief Initialize internal data from the JSON object.
     */
    void initialize();

    /**
     * @brief Replace every account with the ones a freshly configured server has.
     *
     * The administrator, with the password given, and the account cluster peers connect as.
     * Anything else belonged to the configuration being replaced.
     *
     * @param administratorPassword Password the administrator will sign in with.
     */
    void resetUsersUnlocked(const sptk::String& administratorPassword, const sptk::String& clusterPassword);

    void loadConfigurationUnlocked(const sptk::Buffer& config);
    void saveConfigurationUnlocked(sptk::Buffer& config) const;
    void saveConfigurationUnlocked() const;

    /**
     * @brief Writes the configuration in its full form, whatever shape the file has.
     *
     * The on-disk file is trimmed to StartupSettings once this node's row holds the rest, but a
     * last-good copy has to carry everything it must be able to put back - persistence's storage
     * URI included. This writes the full Settings object, so a rollback can restore a node whose
     * file no longer names them.
     */
    void saveFullConfigurationUnlocked(sptk::Buffer& config) const;

    /// The configuration the setup screens work from, complete in both storage modes: a template
    /// file when the file is authoritative, or a full snapshot of what the node runs when its
    /// settings live in xmq_node and the file is only a bootstrap stub.
    void loadBootstrapTemplate(const std::filesystem::path& templateFile, sptk::xdoc::Document& document) const;

    /**
     * @brief Rewrites the file in its StartupSettings form, when this node's database holds the rest.
     *
     * Called once the node's row exists - on the first start that creates it, and on every start
     * that finds one - so the file stops carrying a copy of settings it no longer decides. The file
     * is only written when it differs, so a start does not touch its timestamp for nothing.
     */
    void rewriteConfigurationFromRowUnlocked() const;

    /**
     * @brief Writes the limits sections into this node's row in the shared database.
     *
     * The limits are the node's row now, so what the interface sets has to be written there and
     * not only into the file. Called under the configuration's write lock: it reads the path and
     * the identity from their members rather than through accessors that take that same lock.
     *
     * Does nothing when there is no shared database - a SQLite node keeps its configuration in
     * the file, as before - or when the row does not exist yet. Throws if the row exists and
     * cannot be written, so the caller can leave the configuration unchanged.
     */
    void saveLimitsToNodeRow(const CServerLimits* serverLimits, const CQueueLimits* queueLimits);

    /**
     * @brief Writes the logging section into this node's row, as JSON.
     *
     * The same rule as the queue limits: the row is the configuration once it exists, and the file
     * is the copy. Called under the configuration's write lock.
     */
    void saveLoggingToNodeRow(const CLogging& logging);

    /// Writes the alerts section into this node's row, as JSON, under the write lock.
    void saveAlertsToNodeRow();

    /// Writes the listener array into this node's row, under the configuration's write lock.
    void saveListenersToNodeRow();

    /// Sets the port of the listener with this protocol, in memory - the row's copy is written
    /// from it. Does nothing when the node has no such listener.
    void setListenerPort(const sptk::String& protocol, int port);

    /// Writes the web interface's port and scheme into this node's row, under the write lock.
    void saveWebServiceToNodeRow();

    /// Writes the persistence switches and pool sizes into this node's row, under the write lock.
    void savePersistenceToNodeRow();

    /// Writes the bridge array into this node's row, under the write lock.
    void saveBridgesToNodeRow();
    void updateUsers();

    /**
     * @brief Path of the users file: the one given on the command line, or 'xmq_users.conf'
     * beside the configuration file it belongs to.
     * @return the users file path, or empty when the configuration was not loaded from a file.
     */
    [[nodiscard]] std::filesystem::path usersPathUnlocked() const;

public:
    /**
     * @brief Where the accounts are kept: the configured database, or an SQLite file.
     *
     * The setting names any database SPTK can reach. Left out, it is xmq_users.db beside the
     * configuration file - the same rule the users file follows, so a fresh installation needs no
     * database and no setting, and two brokers configured in different directories do not share
     * accounts without being told to.
     *
     * @return A connection string, or empty when the configuration came from no file and none was
     *         configured - in which case there is nowhere to put a default.
     */
    [[nodiscard]] sptk::String userDatabaseUri() const;

    /// Hashing cost for new passwords, as configured, or PasswordHash's own default.
    [[nodiscard]] int passwordIterations() const;

    /**
     * @brief The secret this node presents to the other nodes of its cluster.
     *
     * The same on every node, and readable here because a node has to be able to send it. What
     * incoming peers are checked against is the 'cluster' account's verifier in the accounts
     * database, which cannot be read back - presenting a secret and checking one are different
     * needs, and storing one thing for both is what kept every password recoverable.
     *
     * Read from the accounts database on each use so every node uses the same credential.
     * @return the verified database credential, or empty when unavailable.
     */
    [[nodiscard]] sptk::String clusterPassword() const;

private:
    /**
     * @brief Captures a legacy secret in memory for migration to the accounts database.
     *
     * Called on the one reading that can still see it - before the accounts become verifiers -
     * because a node has to present this secret to its peers and a verifier cannot be presented.
     * Does nothing when a legacy configuration already supplied one.
     */
    void captureClusterSecretUnlocked();

    /**
     * @brief Opens the accounts database, migrates the file into it, and hands it to the manager.
     *
     * Failing to reach it is reported and no more: the accounts read from the file are already in
     * memory, so the broker goes on working with them rather than starting with nobody able to
     * sign in. What must not happen is the other reading - that an unreachable database means no
     * accounts and therefore no passwords - and it does not, because nothing is cleared here.
     */
    void openUserDatabaseUnlocked();

    /**
     * @brief Reads this node's row from the shared database and takes the cluster settings from it.
     *
     * The settings that describe a cluster - the storage, the accounts database, the switches and
     * this node's name and address - are shared data and live in the SQL database, one row per
     * node keyed by the GUID. A node that has no row yet gets one, filled from the configuration
     * it started with, so that the interface has something to edit and the next start has a row
     * to read.
     *
     * SQLite is not a cluster database and is left alone: the file belongs to one machine. An SQL
     * database of the kind a cluster uses that cannot be read stops the start here, with the
     * reason - unlike the accounts, which fall back to the file in memory, there is no safe
     * guess about whether this node belongs to a cluster.
     */
    void applyClusterConfigurationUnlocked(bool fileHasListeners);

    /**
     * @brief Synchronises peer certificates from the shared database to the trust store.
     *
     * Each node writes its own PEM certificate to the shared database at startup;
     * this method reads every other node's certificate from the database and writes it
     * to the peers directory, replacing the manual upload on the SSL Keys screen for
     * cluster members. Nodes without a certificate in the database are skipped.
     * @param store    The cluster store, already opened on the shared database.
     * @param nodeId   This node's GUID, to skip its own certificate.
     */
    static void syncPeerCertificates(ClusterStore& store, const sptk::String& nodeId);

    /// Where the accounts live, for callers that already hold the lock.
    [[nodiscard]] sptk::String userDatabaseUriUnlocked() const;

public:
    /**
     * @brief Why the shared cluster configuration could not be read, or empty when it could.
     *
     * A server refuses to start with it: a node that cannot read whether it belongs to a cluster
     * has no safe guess. Loading a configuration does not throw for it, since a tool that reads
     * one is not starting a broker.
     */
    [[nodiscard]] sptk::String clusterConfigurationError() const;

    /// The accounts database pool, when it opened; the cluster configuration reads through it.
    [[nodiscard]] std::shared_ptr<sptk::DatabaseConnectionPool> accountsPool() const;

    /// What this node answers pre-shared key handshakes with.
    struct PskKeys
    {
        /// The configured key file, when the source serves one; empty otherwise.
        std::filesystem::path m_file;
        /// The keys themselves, merged from the file and the shared table, as identity to raw key.
        std::map<std::string, std::string> m_identities;
    };

    /**
     * @brief The pre-shared keys this node serves, after the configured source is applied.
     *
     * "file" hands back the configured path untouched, and no identities: SPTK reads the file.
     * "database" and "both" read the shared xmq_psk_identity table - one row per device for the
     * whole cluster - into memory, so nothing is written to disk on the way. In "both" a database
     * row wins over a file line for the same identity and the collision is logged: the table is
     * the record someone edited, and the file is what was there before.
     *
     * Also records the cursor the next applyPskChanges() reads from.
     *
     * @return the keys to serve; both members empty when none are configured.
     */
    [[nodiscard]] PskKeys effectivePskKeys();

    /**
     * @brief Reads the changes made since the last call and merges them into the served set.
     *
     * The cursor is the database's own clock, minus a window wide enough to cover a write that
     * started before one already read and committed after it; the overlap re-reads a few rows,
     * which is harmless because applying a row is idempotent. A node that has no cursor - it has
     * just started - or one older than the tombstone retention reads the table whole instead.
     *
     * @return true when the set changed, so the caller has to reload the TLS keys.
     */
    bool applyPskChanges();

    /// This node's GUID, as kept in `xmq_node.id` beside the configuration file; empty when the
    /// configuration came from no file and there is nowhere to keep one.
    [[nodiscard]] sptk::String nodeIdentity() const;

    /// The cluster's own store, shared through the accounts database, or null when the node has
    /// no database to share. Callers ask isClusterDatabase() before trusting a row to it: a SQLite
    /// file is one machine's, and a cluster's configuration cannot live in one.
    [[nodiscard]] std::shared_ptr<ClusterStore> clusterStore() const;

    /// Import certificates registered since startup before connecting to a new peer.
    void refreshPeerCertificates();

    /**
     * @brief Make this node the first member of a cluster whose state lives in the named storage.
     *
     * The Standalone to Cluster transition writes the same settings as joining:
     * the storage turned on, the accounts database pointed at the cluster's,
     * the cluster enabled - and keeps the previous configuration as the last-good copy. MQTT is
     * recreated within the running process to take its place in the cluster.
     *
     * @param redisUri          The shared storage.
     * @param databaseUri       The shared accounts database (PostgreSQL or MySQL).
     *
     * Returns an error text, or empty when the configuration is on disk. The storage having been
     * checked for another cluster is the caller's business: this only writes.
     */
    sptk::String applyClusterEnable(const sptk::String& redisUri, const sptk::String& databaseUri);

    /**
     * @brief Take this node out of its cluster: the row and the configuration say the node is not a
     * cluster node, and the next start serves standalone on the storage it keeps.
     *
     * The memberships are the caller's business: the node leaves the cluster before this, so that
     * the next start finds it gone rather than rejoining by this node's own membership.
     *
     * Returns an error text, or empty when the configuration is on disk.
     */
    sptk::String applyClusterDisable();

    /**
     * @brief Join the selected cluster: switch the storage and the accounts database
     * to the cluster's, turn the cluster on, and write the configuration back.
     *
     * The bootstrap file is where the SQL URI lives, so joining writes it there; MQTT is
     * recreated within the process and reads the rest from the shared database. Returns an
     * error text, or empty when the configuration is on disk.
     */
    sptk::String applyClusterJoin(const sptk::String& redisUri, const sptk::String& databaseUri);

    /// Capture the running configuration before changing role (SQL overrides included).
    sptk::String keepLastGoodConfiguration();

    /**
     * @brief Writes the last-good copy beside the configuration, unlocked.
     *
     * Full form when this node's row holds the rest - a rollback has to put back what the trimmed
     * file no longer names, the storage URI first - and the file itself (byte for byte) otherwise,
     * so a hand-edited configuration is restored exactly as it was. Returns an error text, or
     * empty when the copy is in place.
     */
    sptk::String keepLastGoodUnlocked();

    /**
     * @brief A start after Accept failed: the previous configuration is put back, the pending
     * accept is gone, and the node's row in the cluster's database is marked Failed with the
     * reason, as best it can be reached. Returns empty when the rollback happened.
     */
    sptk::String rollbackPendingAccept(const sptk::String& reason);
private:
    [[nodiscard]] std::filesystem::path lastGoodPath() const;

    /// The configured hashing cost, for callers that already hold the lock.
    [[nodiscard]] int passwordIterationsUnlocked() const;

    /// Where the accounts are stored, for callers that already hold the lock.
    [[nodiscard]] sptk::String accountsLocationUnlocked() const;

public:

private:

    /**
     * @brief Read the accounts from the users file into the authentication settings.
     *
     * Accounts kept in the configuration file are used when there is no users file yet, so a
     * configuration written by an older version still works.
     *
     * @return true if the users file existed; false when the accounts came from the configuration
     *         and the caller must write them out before the configuration is saved without them.
     */
    [[nodiscard]] bool loadUsersUnlocked();

    /**
     * @brief Write the accounts to the users file.
     *
     * Kept out of the configuration file deliberately: credentials belong in a file of their own,
     * which can be given its own permissions, and which stays readable when the configuration
     * beside it does not parse.
     */
    void saveUsersUnlocked() const;

    /// Writes the accounts to a named file, whatever the accounts' home is.
    void saveUsersToFileUnlocked(const std::filesystem::path& usersPath) const;
};

} // namespace xmq
