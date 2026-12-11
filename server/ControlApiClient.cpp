#include "ControlApiClient.h"

#include "service/CLogin.h"
#include "service/CLoginResponse.h"

#include <sptk5/net/HttpConnect.h>
#include <sptk5/net/SSLSocket.h>
#include <sptk5/xdoc/Document.h>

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
        throw Exception("Control API " + method + " at " + m_options.m_host + ":" +
                        to_string(m_options.m_port) + " returned HTTP " + to_string(status));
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
