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

#include "common/DirectoryNames.h"
#include "server/ManagementAuth.h"
#include "server/Settings/Settings.h"
#include "service/CManagementAuth.h"
#include "test/TestServers.h"

#include <gtest/gtest.h>
#include <sptk5/xdoc/Document.h>

using namespace std;
using namespace sptk;
using namespace xmq;

namespace {
CManagementAuth jwtConfig()
{
    CManagementAuth config;
    config.m_mode = "jwt";
    config.m_group_mappings = "idp-admins => Administrators";
    config.m_jwt.m_algorithm = "HS256";
    config.m_jwt.m_secret = "test-secret";
    config.m_jwt.m_issuer = "https://idp.example";
    config.m_jwt.m_username_claim = "sub";
    config.m_jwt.m_groups_claim = "groups";
    return config;
}

CManagementAuth ldapConfig()
{
    CManagementAuth config;
    config.m_mode = "ldap";
    config.m_group_mappings = "cn=admins,ou=groups,dc=example,dc=org => Administrators";
    config.m_ldap.m_uri = "ldaps://directory.example:636";
    config.m_ldap.m_base = "dc=example,dc=org";
    config.m_ldap.m_bind_dn = "cn=svc,dc=example,dc=org";
    config.m_ldap.m_bind_password = "secret";
    return config;
}
} // namespace

TEST(ManagementAuthConfigTests, validJwtAndLdapConfigurationsAreAccepted)
{
    EXPECT_EQ("local", ManagementAuth::mode(CManagementAuth{}));
    EXPECT_NO_THROW(ManagementAuth::validateConfiguration(jwtConfig()));
    EXPECT_NO_THROW(ManagementAuth::validateConfiguration(ldapConfig()));
}

TEST(ManagementAuthConfigTests, jwtRequiresAKeyAndIssuerAndExactKeyShape)
{
    auto noIssuer = jwtConfig();
    noIssuer.m_jwt.m_issuer = "";
    EXPECT_THROW(ManagementAuth::validateConfiguration(noIssuer), invalid_argument);

    auto noSecret = jwtConfig();
    noSecret.m_jwt.m_secret = "";
    EXPECT_THROW(ManagementAuth::validateConfiguration(noSecret), invalid_argument);

    auto bothKeys = jwtConfig();
    bothKeys.m_jwt.m_public_key = "-----BEGIN PUBLIC KEY-----";
    EXPECT_THROW(ManagementAuth::validateConfiguration(bothKeys), invalid_argument);

    auto unsupported = jwtConfig();
    unsupported.m_jwt.m_algorithm = "RS384";
    EXPECT_THROW(ManagementAuth::validateConfiguration(unsupported), invalid_argument);

    auto plainHttpJwks = jwtConfig();
    plainHttpJwks.m_jwt.m_algorithm = "RS256";
    plainHttpJwks.m_jwt.m_secret = "";
    plainHttpJwks.m_jwt.m_jwks_url = "http://idp.example/jwks";
    EXPECT_THROW(ManagementAuth::validateConfiguration(plainHttpJwks), invalid_argument);
}

TEST(ManagementAuthConfigTests, ldapRefusesPlaintextBindsAndIncompleteFilters)
{
    auto plain = ldapConfig();
    plain.m_ldap.m_uri = "ldap://directory.example:389";
    plain.m_ldap.m_start_tls = false;
    EXPECT_THROW(ManagementAuth::validateConfiguration(plain), invalid_argument);

    auto noBase = ldapConfig();
    noBase.m_ldap.m_base = "";
    EXPECT_THROW(ManagementAuth::validateConfiguration(noBase), invalid_argument);

    auto halfBind = ldapConfig();
    halfBind.m_ldap.m_bind_password = "";
    EXPECT_THROW(ManagementAuth::validateConfiguration(halfBind), invalid_argument);

    auto badFilter = ldapConfig();
    badFilter.m_ldap.m_user_filter = "(uid={username})(cn={username})";
    EXPECT_THROW(ManagementAuth::validateConfiguration(badFilter), invalid_argument);

    auto badMapping = ldapConfig();
    badMapping.m_group_mappings = "not-a-dn => Administrators";
    EXPECT_THROW(ManagementAuth::validateConfiguration(badMapping), invalid_argument);
}

TEST(ManagementAuthConfigTests, jwtClaimGroupsMapToConfiguredXmqGroups)
{
    const auto mapped = ManagementAuth::mapGroups(
        "idp-admins => Administrators\nidp-readers => Operators\n",
        {"idp-admins", "unrelated"});
    EXPECT_EQ((vector<string>{"Administrators"}), mapped);

    const auto passThrough = ManagementAuth::mapGroups("", {"Administrators", "Operators"});
    EXPECT_EQ((vector<string>{"Administrators", "Operators"}), passThrough);
}

TEST(ManagementAuthConfigTests, settingsLoadAndSaveManagementAuth)
{
    const auto file = filesystem::temp_directory_path() /
                      ("xmq_management_auth_" + to_string(::getpid()) + ".conf");
    error_code ignored;
    filesystem::remove(file, ignored);

    Settings::createConfiguration(file, file.parent_path() / "no_such_template.conf");
    xdoc::Document document;
    Buffer original;
    original.loadFromFile(file);
    ASSERT_NO_THROW(document.load(original));
    const auto node = document.root()->pushNode("management_auth", xdoc::Node::Type::Object);
    auto configured = jwtConfig();
    configured.unload(node);
    Buffer configuredText;
    document.exportTo(xdoc::DataFormat::JSON, configuredText, true);
    configuredText.saveToFile(file);

    Settings settings;
    ASSERT_NO_THROW(settings.loadConfiguration(file));
    const auto loaded = settings.managementAuth();
    EXPECT_EQ("jwt", ManagementAuth::mode(loaded));
    EXPECT_EQ("HS256", string(loaded.m_jwt.m_algorithm.asString().c_str()));
    EXPECT_EQ("https://idp.example", string(loaded.m_jwt.m_issuer.asString().c_str()));
    EXPECT_EQ("test-secret", string(loaded.m_jwt.m_secret.asString().c_str()));

    const auto redacted = settings.redactedConfigurationJson();
    EXPECT_EQ(string::npos, redacted.find("test-secret")) << redacted;
    EXPECT_NE(string::npos, redacted.find("*****")) << redacted;
    xdoc::Document saved;
    ASSERT_NO_THROW(saved.load(redacted));
    const auto savedNode = saved.root()->findFirst("management_auth");
    ASSERT_TRUE(savedNode);
    EXPECT_EQ("jwt", string(savedNode->findFirst("mode")->getString()));
    EXPECT_EQ("*****", string(savedNode->findFirst("jwt")->getString("secret")));
    EXPECT_EQ("https://idp.example", string(savedNode->findFirst("jwt")->getString("issuer")));

    filesystem::remove(file, ignored);
}
