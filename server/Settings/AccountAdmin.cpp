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

#include "AccountAdmin.h"

#include "PasswordHash.h"
#include "PasswordImport.h"
#include "Settings.h"
#include "UserManager.h"

#include <sptk5/cutils>

#include <algorithm>
#include <set>

using namespace std;
using namespace sptk;

namespace xmq {

namespace {

/**
 * @brief Writes a file so that a reader never sees a half-written one.
 *
 * A password file that was truncated by a crash is a file no account can be read from, and the
 * broker would start with nobody able to sign in. Written beside the target and renamed over it,
 * as the configuration and the users file are.
 */
void writeAtomically(const filesystem::path& path, const string& text)
{
    auto temporary = path;
    temporary += ".tmp";

    try
    {
        Buffer(text).saveToFile(temporary);
        error_code permissionsError;
        filesystem::permissions(temporary,
                                filesystem::perms::owner_read | filesystem::perms::owner_write |
                                    filesystem::perms::group_read,
                                filesystem::perm_options::replace, permissionsError);
        if (permissionsError)
        {
            CERR("Cannot restrict the permissions of " << temporary.string() << ": "
                                                       << permissionsError.message());
        }

        error_code errorCode;
        filesystem::rename(temporary, path, errorCode);
        if (errorCode)
        {
            throw Exception("Can't replace " + path.string() + ": " + errorCode.message());
        }
    }
    catch (...)
    {
        error_code ignored;
        filesystem::remove(temporary, ignored);
        throw;
    }
}

/// The name of an account, checked where it is chosen. A name with a colon in it cannot be read
/// back out of a password file, and a name of nothing cannot be written into one at all.
void checkUsername(const string& username)
{
    if (username.empty())
    {
        throw Exception("An account needs a name");
    }
    if (username.find(':') != string::npos)
    {
        throw Exception("An account name cannot contain ':' - " + username);
    }
    for (const auto character: username)
    {
        if (static_cast<unsigned char>(character) < 0x20)
        {
            throw Exception("An account name cannot contain control characters - " + username);
        }
    }
}

} // namespace

AccountAdmin::AccountAdmin(const filesystem::path& configurationFile, const filesystem::path& usersFile)
    : m_settings(std::make_unique<Settings>())
{
    // The same paths a start from the command line would use, so the tool changes the store the
    // broker reads rather than a second one beside it.
    m_settings->loadConfiguration(configurationFile, usersFile);
}

AccountAdmin::~AccountAdmin() = default;

string AccountAdmin::location() const
{
    return m_settings->accountsLocation();
}

void AccountAdmin::add(const string& username, const string& password)
{
    checkUsername(username);

    auto& users = m_settings->userManager();
    if (users.hasUser(username))
    {
        throw Exception("There is already an account named '" + username + "' in " + location() + ".");
    }
    if (password.empty())
    {
        throw Exception("The password of '" + username + "' cannot be empty");
    }

    CUser account;
    account.m_username = username;
    account.m_password = password;
    account.m_is_enabled = true;

    try
    {
        users.addUser(account);
    }
    catch (const Exception& exception)
    {
        // The accounts judge a password where it is chosen, and the one sentence they answer with
        // is about the password, not about the account it was chosen for.
        throw Exception("The password of '" + username + "' is not acceptable: " + exception.message());
    }
}

void AccountAdmin::changePassword(const string& username, const string& password)
{
    checkUsername(username);

    auto& users = m_settings->userManager();
    if (!users.hasUser(username))
    {
        throw Exception("There is no account named '" + username + "' in " + location() + ".");
    }
    if (password.empty())
    {
        throw Exception("The password of '" + username + "' cannot be empty");
    }

    auto account = users.findUser(username);
    account.m_password = password;

    try
    {
        users.modifyUser(account);
    }
    catch (const Exception& exception)
    {
        throw Exception("The password of '" + username + "' is not acceptable: " + exception.message());
    }
}

void AccountAdmin::remove(const string& username)
{
    auto& users = m_settings->userManager();
    if (!users.hasUser(username))
    {
        throw Exception("There is no account named '" + username + "' in " + location() + ".");
    }

    users.removeUser(users.findUser(username));
}

vector<string> AccountAdmin::usernames() const
{
    vector<string> names;
    for (const auto& account: m_settings->userManager().getUsers(".*", true))
    {
        names.push_back(account.m_username.asString());
    }
    sort(names.begin(), names.end());
    return names;
}

AccountAdmin::ImportResult AccountAdmin::importPasswordFile(const filesystem::path& file)
{
    error_code errorCode;
    if (!filesystem::exists(file, errorCode))
    {
        throw Exception("Password file " + file.string() + " does not exist");
    }

    Buffer content;
    content.loadFromFile(file);

    const auto entries = PasswordImport::parse(static_cast<string_view>(content));

    set<string> existing;
    for (const auto& name: usernames())
    {
        existing.insert(name);
    }
    const auto plan = PasswordImport::plan(entries, existing);

    ImportResult result;
    result.m_skipped = plan.m_existing.size();
    for (const auto& entry: plan.m_unsupported)
    {
        result.m_problems.push_back(entry.m_username + ": " + entry.m_reason);
    }
    for (const auto& entry: plan.m_invalid)
    {
        result.m_problems.push_back(entry.m_reason);
    }

    auto& users = m_settings->userManager();
    for (const auto& entry: plan.m_new)
    {
        // A clear-text line is hashed on the way in; a verifier is stored as it arrived, which is
        // what makes a $7$ file usable without knowing the passwords in it.
        CUser account;
        account.m_username = entry.m_username;
        account.m_password = entry.m_plaintext
                                 ? PasswordHash::hash(entry.m_verifier, users.passwordIterations())
                                 : String(entry.m_verifier);
        account.m_is_enabled = true;

        try
        {
            users.addUser(account);
            ++result.m_added;
        }
        catch (const Exception& exception)
        {
            result.m_problems.push_back(entry.m_username + ": " + exception.message());
        }
    }

    return result;
}

AccountAdmin::ExportResult AccountAdmin::exportPasswordFile(const filesystem::path& file) const
{
    vector<pair<string, string>> lines;
    ExportResult                 result;

    for (const auto& account: m_settings->userManager().getUsers(".*", false))
    {
        const auto verifier = account.m_password.asString();
        if (verifier.empty())
        {
            // An account whose password was never set cannot sign in, and a line without a verifier
            // is not something an import would accept. Left out, and counted.
            ++result.m_withoutPassword;
            continue;
        }
        lines.emplace_back(account.m_username.asString(), verifier);
    }
    sort(lines.begin(), lines.end());

    string text = "# XMQ accounts, in the password-file shape xmq_passwd reads. "
                  "The verifiers are XMQ's own, so mosquitto_passwd cannot read this.\n";
    for (const auto& [username, verifier]: lines)
    {
        text += username;
        text += ':';
        text += verifier;
        text += '\n';
    }

    writeAtomically(file, text);
    result.m_written = lines.size();
    return result;
}

} // namespace xmq
