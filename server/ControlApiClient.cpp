#include "ControlApiClient.h"

#include "Settings/Settings.h"
#include "service/CLogin.h"
#include "service/CLoginResponse.h"

#include <sptk5/net/HttpConnect.h>
#include <sptk5/net/SSLSocket.h>
#include <sptk5/xdoc/Document.h>

#include <filesystem>
#include <memory>

using namespace std;
using namespace sptk;

namespace xmq {

ControlApiClient::ControlApiClient(const Options& options): m_options(options)
{
    if (m_options.m_port == 0)
    {
        throw Exception("The Control API port is not set.");
    }
    if (m_options.m_host.empty())
    {
        throw Exception("The Control API host is not set.");
    }
    if (m_options.m_username.empty() || m_options.m_password.empty())
    {
        throw Exception("The Control API needs an administrator name and password.");
    }
    if (m_options.m_timeout <= chrono::milliseconds::zero())
    {
        throw Exception("The Control API timeout must be positive.");
    }
    if (m_options.m_encrypted && m_options.m_verifyCertificate && m_options.m_caCertificate.empty())
    {
        throw Exception("The Control API needs a trusted certificate for its TLS port.");
    }
}

ControlApiClient::Options ControlApiClient::fromConfiguration(const filesystem::path& configuration,
                                                             const String& host, const int port, const String& username,
                                                             const String& password, const String& certificateFile,
                                                             const bool insecure)
{
    Settings settings;
    settings.loadConfiguration(configuration);
    const auto configuredPort = settings.m_web_service.m_listener_port.asInteger();
    const auto effectivePort = port > 0 ? port : static_cast<int>(configuredPort);
    if (effectivePort < 1 || effectivePort > 65535)
    {
        throw Exception("No usable configuration interface port in " + configuration.string() +
                        "; set --api-port.");
    }
    const bool encrypted = settings.m_web_service.m_encrypted.isNull() || settings.m_web_service.m_encrypted.asBool();

    filesystem::path certificate = certificateFile.empty()
                                       ? filesystem::path(settings.m_web_service.m_certfile.asString().c_str())
                                       : filesystem::path(certificateFile.c_str());
    if (certificate.empty())
    {
        certificate = configuration.parent_path() / "certs/node.crt";
    }
    if (const auto text = certificate.generic_string(); text.starts_with("${ProgramCerts}/"))
    {
        certificate = configuration.parent_path() / "certs" / text.substr(16);
    }

    Options options;
    options.m_host = host;
    options.m_port = static_cast<uint16_t>(effectivePort);
    options.m_username = username;
    options.m_password = password;
    options.m_caCertificate = certificate;
    options.m_encrypted = encrypted;
    options.m_verifyCertificate = !insecure;
    return options;
}

void ControlApiClient::post(const String& method, const WSComplexType& input, WSComplexType& output,
                            const String& token)
{
    shared_ptr<TCPSocket> socket;
    if (m_options.m_encrypted)
    {
        auto tls = make_shared<SSLSocket>();
        // The node's own certificate is the trust anchor: a fresh installation signs it itself,
        // and there is no public CA to ask. Verification is explicit, never silently skipped.
        const auto verifyMode = m_options.m_verifyCertificate ? 1 : 0;
        tls->loadKeys(SSLKeys({}, {}, "", m_options.m_caCertificate, verifyMode, 1));
        socket = tls;
    }
    else
    {
        socket = make_shared<TCPSocket>();
    }
    socket->open(Host(m_options.m_host, m_options.m_port), Socket::OpenMode::CONNECT, true, m_options.m_timeout);

    HttpConnect http(socket);
    http.requestHeaders()["Content-Type"] = "application/json";
    xdoc::Document request;
    input.unload(request.root());
    Buffer body, response;
    request.exportTo(xdoc::DataFormat::JSON, body);
    const HttpConnect::BearerAuthorization authorization(token);
    const auto status = http.cmd_post("/" + method, {}, body, response, {},
                                      token.empty() ? nullptr : &authorization, m_options.m_timeout);
    if (status != 200)
    {
        // A refusal carries the server's own reason in the fault object; keep it, do not replace
        // it with the status alone.
        String reason;
        try
        {
            xdoc::Document fault;
            fault.load(response);
            const auto errorNode = fault.root()->findFirst("error", xdoc::SearchMode::ImmediateChild);
            reason = errorNode ? errorNode->getString() : String();
        }
        catch (const std::exception&)
        {
            reason = String();
        }
        auto message = "Control API " + method + " at " + m_options.m_host + ":" +
                       to_string(m_options.m_port) + " returned HTTP " + to_string(status);
        if (!reason.empty())
        {
            message += ": " + reason;
        }
        throw Exception(message);
    }
    xdoc::Document result;
    result.load(response);
    output.load(result.root());
}

void ControlApiClient::login()
{
    CLogin request;
    request.m_username = m_options.m_username;
    request.m_password = m_options.m_password;
    CLoginResponse response;
    post("Login", request, response, {});
    if (!response.m_result.m_success.asBool())
    {
        throw Exception("Control API login at " + m_options.m_host + ":" + to_string(m_options.m_port) +
                        " failed: " + response.m_result.m_description.asString());
    }
    m_token = response.m_token.asString();
    if (m_token.empty())
    {
        throw Exception("Control API login at " + m_options.m_host + ":" + to_string(m_options.m_port) +
                        " returned no token");
    }
}

void ControlApiClient::call(const String& method, const WSComplexType& input, WSComplexType& output)
{
    if (m_token.empty())
    {
        login();
    }
    post(method, input, output, m_token);
}

} // namespace xmq
