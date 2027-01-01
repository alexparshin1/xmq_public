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

#include "AuditLog.h"
#include "HostMetrics.h"
#include "JWTManager.h"
#include "server/Server.h"
#include "service/CXmqServiceBase.h"
#include "storage/RedisStorage.h"

#include <set>
#include <string_view>

namespace xmq {

class ControlService final : public CXmqServiceBase
{
public:
    /**
     * @brief Constructor.
     * @param controller        Controller the service reaches the server through.
     * @param redisStorage      The Redis facade; when empty one is taken from the running server
     *                          or built for the configured URI on first use.
     */
    explicit ControlService(IServerController* controller, SRedisStorage redisStorage = {});

    /**
     * @brief Destructor.
     */
    ~ControlService() override = default;

    void GetClientSessions(const CGetClientSessions& input, CGetClientSessionsResponse& output, sptk::HttpAuthentication* authentication) override;
    void ClientControl(const CClientControl& input, CClientControlResponse& output, sptk::HttpAuthentication* authentication) override;
    void GetSubscriptions(const CGetSubscriptions& input, CGetSubscriptionsResponse& output, sptk::HttpAuthentication* authentication) override;
    void SSLKeysControl(const CSSLKeysControl& input, CSSLKeysControlResponse& output, sptk::HttpAuthentication* auth) override;
    void LimitsControl(const CLimitsControl& input, CLimitsControlResponse& output, sptk::HttpAuthentication* authentication) override;
    void ListenerControl(const CListenerControl& input, CListenerControlResponse& output, sptk::HttpAuthentication* authentication) override;
    void Login(const CLogin& input, CLoginResponse& output, sptk::HttpAuthentication*) override;
    void LoggingControl(const CLoggingControl& input, CLoggingControlResponse& output, sptk::HttpAuthentication* authentication) override;
    void AuditControl(const CAuditControl& input, CAuditControlResponse& output, sptk::HttpAuthentication* authentication) override;
    void PersistenceControl(const CPersistenceControl& input, CPersistenceControlResponse& output, sptk::HttpAuthentication* authentication) override;
    void PermissionsControl(const CPermissionsControl& input, CPermissionsControlResponse& output, sptk::HttpAuthentication* authentication) override;
    void MosquittoImportControl(const CMosquittoImportControl& input, CMosquittoImportControlResponse& output, sptk::HttpAuthentication* authentication) override;
    void ServiceControl(const CServiceControl& input, CServiceControlResponse& output, sptk::HttpAuthentication* auth) override;
    void InitialSetupControl(const CInitialSetupControl& input, CInitialSetupControlResponse& output, sptk::HttpAuthentication* auth) override;
    void SettingsControl(const CSettingsControl& input, CSettingsControlResponse& output, sptk::HttpAuthentication* auth) override;
    void ServerControl(const CServerControl& input, CServerControlResponse& output, sptk::HttpAuthentication* auth) override;
    void PrometheusControl(const CPrometheusControl& input, CPrometheusControlResponse& output,
                           sptk::HttpAuthentication* auth) override;
    void OtlpControl(const COtlpControl& input, COtlpControlResponse& output,
                     sptk::HttpAuthentication* auth) override;
    void HistoryControl(const CHistoryControl& input, CHistoryControlResponse& output,
                        sptk::HttpAuthentication* auth) override;
    void GetMetricsHistory(const CGetMetricsHistory& input, CGetMetricsHistoryResponse& output,
                           sptk::HttpAuthentication* auth) override;
    void AlertControl(const CAlertControl& input, CAlertControlResponse& output,
                      sptk::HttpAuthentication* auth) override;
    void GetAlerts(const CGetAlerts& input, CGetAlertsResponse& output,
                   sptk::HttpAuthentication* auth) override;
    void TraceControl(const CTraceControl& input, CTraceControlResponse& output,
                      sptk::HttpAuthentication* auth) override;
    void GetDiagnosticArchive(const CGetDiagnosticArchive& input, CGetDiagnosticArchiveResponse& output,
                              sptk::HttpAuthentication* auth) override;
    void GetBackupArchive(const CGetBackupArchive& input, CGetBackupArchiveResponse& output,
                          sptk::HttpAuthentication* auth) override;
    void GetTemplateArchive(const CGetTemplateArchive& input, CGetTemplateArchiveResponse& output,
                            sptk::HttpAuthentication* auth) override;
    void GetBackupDefaults(const CGetBackupDefaults& input, CGetBackupDefaultsResponse& output,
                           sptk::HttpAuthentication* auth) override;
    void RestoreBackup(const CRestoreBackup& input, CRestoreBackupResponse& output,
                       sptk::HttpAuthentication* auth) override;
    void GetStatistics(const CGetStatistics& input, CGetStatisticsResponse& output, sptk::HttpAuthentication* auth) override;
    void CountState(const CCountState& input, CCountStateResponse& output, sptk::HttpAuthentication* auth) override;
    sptk::String findBridgePassword(int bridgeId) const;
    void UserControl(const CUserControl& input, CUserControlResponse& output, sptk::HttpAuthentication* authentication) override;
    void ExportUsers(const CExportUsers& input, CExportUsersResponse& output, sptk::HttpAuthentication* authentication) override;

    void ExtensionControl(const CExtensionControl& input, CExtensionControlResponse& output,
                          sptk::HttpAuthentication* authentication) override;

    void SchemaPolicyControl(const CSchemaPolicyControl& input, CSchemaPolicyControlResponse& output,
                             sptk::HttpAuthentication* authentication) override;

    void BehaviourPolicyControl(const CBehaviourPolicyControl& input, CBehaviourPolicyControlResponse& output,
                                sptk::HttpAuthentication* authentication) override;

    void TransformationPolicyControl(const CTransformationPolicyControl& input,
                                     CTransformationPolicyControlResponse& output,
                                     sptk::HttpAuthentication* authentication) override;

    void SparkplugControl(const CSparkplugControl& input, CSparkplugControlResponse& output,
                          sptk::HttpAuthentication* authentication) override;

    void MqttAddonsControl(const CMqttAddonsControl& input, CMqttAddonsControlResponse& output,
                           sptk::HttpAuthentication* authentication) override;

    void UserGroupControl(const CUserGroupControl& input, CUserGroupControlResponse& output,
                          sptk::HttpAuthentication* authentication) override;

    void SetupState(const CSetupState& input, CSetupStateResponse& output,
                    sptk::HttpAuthentication* authentication) override;

    void BridgeControl(const CBridgeControl& input, CBridgeControlResponse& output, sptk::HttpAuthentication* authentication) override;

    /**
     * @brief The OpenAPI document the interface and clients download.
     *
     * Generated from the WSDL by wsdl2cxx; the generated text is post-processed here so the
     * document says what the API actually does: 401/403/400/404/406/500 responses with a shared
     * Error schema, per-operation response codes and the two authentication scenarios.
     * @return The document, as a JSON string.
     */
    sptk::String openapi() const override;

    /**
     * @brief Turn an uncaught error into an HTTP error response.
     *
     * The base implementation writes an error_code/error_description body with HTTP 200 - a
     * refusal the interface has to read the body to notice. Here this throws the corresponding
     * HTTPException so the wire carries the real status: 401/403 for authentication and permission
     * failures (carried by the exceptions themselves), 404 for an operation this service does not
     * have, and 500 for anything else unexpected.
     * @param xmlContent   Incoming XML request, or nullptr if JSON.
     * @param jsonContent  Incoming JSON request, or nullptr if XML.
     * @param error        Error description.
     * @param errorCode    HTTP status carried by the exception, or 0.
     * @throws sptk::HTTPException always; this method does not produce a response.
     */
    void handleError(const sptk::xdoc::SNode& xmlContent, const sptk::xdoc::SNode& jsonContent,
                     const sptk::String& error, int errorCode) const override;

    /// Internal execution after administrator or authenticated peer validation; runs off MQTT threads.
    void applyLocalClusterAction(const sptk::String& action);

    void ClusterControl(const CClusterControl& input, CClusterControlResponse& output, sptk::HttpAuthentication* authentication) override;

    /**
     * @brief The running server.
     * @return The server, or nullptr while MQTT is stopped - every caller must check.
     */
    [[nodiscard]] Server* server() const;

    /**
     * @brief Server settings, which outlive any individual server and stay editable while
     * MQTT is stopped.
     */
    [[nodiscard]] const std::shared_ptr<Settings>& getSettings() const;

    /**
     * @brief The running server, for operations that cannot mean anything without one.
     * @throws sptk::Exception when MQTT is stopped.
     */
    [[nodiscard]] Server& requireServer() const;

private:
    /**
     * @brief Install an uploaded certificate and key for the configuration interface.
     * @param keys              Uploaded file content.
     * @param output            Receives a note when the files were installed but not put to use.
     * @throws sptk::Exception when only one of the two was sent, or the files cannot be written.
     */
    void installWebServiceCertificate(const CWebServiceKeys& keys, CSSLKeysControlResponse& output) const;

    /**
     * @brief Issue a fresh self-signed certificate for the configuration interface.
     *
     * Replaces whatever is installed, which is the difference between this and what happens at
     * startup. The way back from a certificate that has expired, or that names a host this
     * machine no longer answers to.
     *
     * @param output            Receives a note when the pair was issued but not put to use.
     * @throws sptk::Exception when the pair cannot be created.
     */
    void reissueWebServiceCertificate(CSSLKeysControlResponse& output) const;

    /**
     * @brief Record a newly installed pair and put the running interface on it.
     * @param certificateFile   Installed certificate.
     * @param privateKeyFile    Installed private key.
     * @param output            Receives a note when the interface kept the previous certificate.
     */
    void applyWebServiceCertificate(const std::filesystem::path& certificateFile,
                                    const std::filesystem::path& privateKeyFile,
                                    CSSLKeysControlResponse&     output) const;

    /**
     * @brief Trust another node by its certificate.
     *
     * Broker-to-broker links are between servers one administrator runs, so the peer's own
     * certificate is what vouches for it: a self-signed certificate is its own authority, and no
     * certificate authority has to exist for the link to be verified.
     *
     * @param peer              Name to keep it under, and the certificate in PEM form.
     * @throws sptk::Exception when the name or the certificate is unusable.
     */
    static void trustPeerCertificate(const CPeerCertificate& peer);

    /**
     * @brief Stop trusting a node.
     * @param peer              Name it was kept under.
     * @throws sptk::Exception when no peer is kept under that name.
     */
    static void distrustPeerCertificate(const CPeerCertificate& peer);

    /**
     * @brief Report the trusted peers and this node's own certificate.
     * @param output            Receives both.
     */
    static void reportPeerCertificates(CSSLKeysControlResponse& output);

    /// Lists the devices the shared table admits, without their keys; nothing on a node that reads
    /// its keys from a file only.
    static void reportPskIdentities(Settings& settings, CSSLKeysControlResponse& output);

    /// Loads the pre-shared keys again after the shared table changed, so the change applies to
    /// this node without a restart. A failure is reported rather than thrown: the table already
    /// holds the new row, and the next start will read it.
    void reloadPskKeys(Settings& settings);

    IServerController* m_controller;
    mutable SRedisStorage m_redisStorage;
    JWTManager m_jwtManager;
    AuditLog   m_auditLog;

    /// Opens and rotates the audit file before a change when audit is enabled; throws when the
    /// destination cannot be used. No-op when audit is disabled.
    void auditPrepare(bool allowWhilePaused = false);

    /// Appends one audit record when audit is enabled. Throws when the record cannot be written.
    void auditEvent(const sptk::String& user, const std::string& operation,
                    const std::string& target, const sptk::HttpAuthentication* authentication,
                    bool success = true, const std::string& detail = {});

    /// The facade URI-scoped operations run through: the injected one, the running server's,
    /// or a URI-facade built without opening a connection.
    [[nodiscard]] SRedisStorage redisStorage() const;

    /**
     * @brief Host and process figures for the dashboard.
     *
     * Held by the service rather than by the server, for the same reason the interface is: they
     * stay meaningful, and keep their CPU baseline, while the server is stopped.
     */
    HostMetrics m_hostMetrics;

    /**
     * @brief Authenticates a control API call and returns the account and its permissions.
     * @throws sptk::Exception when the token is missing, expired or the account is disabled.
     */
    void authenticate(sptk::HttpAuthentication* authentication, CUser& user,
                      std::set<std::string>& permissions);

    /**
     * @brief Refuses an operation when one permission is missing, recording the refusal.
     */
    void requirePermission(const CUser& user, const std::set<std::string>& permissions,
                           const std::string& operation, std::string_view permission,
                           sptk::HttpAuthentication* authentication);

    /// Points the token manager at the state file beside the broker configuration, so a token
    /// issued before a restart is still accepted after it.
    void prepareJwtState();

    /**
     * @brief Whether these credentials are the administrator of a server nobody has set up yet.
     *
     * A freshly installed server has no password on the administrator account, and no password
     * can be matched against one that does not exist - so the user manager refuses it, as it
     * must: the MQTT listeners ask the same question of the same accounts. The interface admits
     * it here instead, and only while it is bound to the loopback address, which is what
     * ServerController::controlServiceAddress() ties to the same condition.
     *
     * @param username          Account name offered.
     * @param password          Password offered, which must be empty for this to be true.
     * @return true if this is the administrator of a server with no password set.
     */
    [[nodiscard]] bool isUnconfiguredAdministrator(const sptk::String& username, const sptk::String& password) const;

    /**
     * @brief Answer the Cluster Configuration screen: the mode, the declared nodes with their
     *        states, the coordinator and the links.
     * @param output            Receives the picture.
     */
    void reportClusterState(CClusterControlResponse& output) const;

    /**
     * @brief Standalone to Cluster: this node is about to become the first member of a cluster on
     *        the named storage.
     *
     * The storage is required to be reachable and to hold no cluster yet, and both are checked
     * before anything is written: use Join cluster for a storage that already holds a cluster,
     * never by pointing a node at it. The configuration is written and the process ends with the
     * restart code; the next start takes the node's place in the cluster.
     *
     * @param input             Carries the storage URI.
     * @param output            Receives the picture after the change.
     */
    void enableClusterMode(const CClusterControl& input, CClusterControlResponse& output) const;

    /**
     * @brief Take a declared node away. A member is refused: it is detached from its own screen
     *        first, which is not this node's to command yet.
     *
     * @param input             Carries the node to remove.
     * @param output            Receives the picture after the change.
     */
    void removeClusterNode(const CClusterControl& input, CClusterControlResponse& output) const;

    /**
     * @brief Join the selected node using its existing configuration in the shared database.
     *
     * Remote requests authenticate with the shared cluster account over TLS.
     *
     * @param input             Carries the node.
     * @param output            Receives the picture after the change.
     */
    void joinClusterNode(const CClusterControl& input, CClusterControlResponse& output) const;

    /**
     * @brief Refuse a setup naming a Redis that cannot be reached, before anything is written.
     *
     * On the setup page an address is what switches persistence on, and a broker pointed at a
     * Redis that is not there still starts: it falls back to keeping everything in memory and
     * says so in the log alone. Checked by connecting and speaking the protocol, so that
     * something else listening on the port is caught as well.
     *
     * @param setup             Settings the setup page sent.
     * @throws sptk::Exception when an address is given and nothing answers as Redis.
     */
    static void requireReachableRedis(const CInitialSetup& setup);
    static void requireReachableDatabase(const CInitialSetup& setup);
};

} // namespace xmq
