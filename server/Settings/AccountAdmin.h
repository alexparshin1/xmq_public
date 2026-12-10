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

#include "base/xmq.h"

#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace xmq {

class Settings;

/**
 * @brief Accounts created, changed and removed from a command line.
 *
 * The broker reads its accounts from one place - the accounts database when one is configured, the
 * users file otherwise - and this is the same place, reached without a broker to talk to. A tool
 * that wrote a second file would be a second answer to the same question, and the answer the
 * broker did not read is the one that would look wrong afterwards.
 *
 * Nothing here is cached and nothing here is queued: an account is written to the store before the
 * call returns, and a running broker picks the change up on the next CONNECT (its verification
 * cache is dropped by the notification that a change through the interface sends, or by SIGHUP when
 * the change was made by this tool).
 */
class XMQ_EXPORT AccountAdmin final
{
public:
    /**
     * @brief What an import of a password file did, and what it refused.
     *
     * An import never fails halfway: every account it can read is added, and the ones it cannot are
     * named in m_problems with the line they came from. A caller reports both, because a file that
     * imported eight of ten accounts is a result an operator has to see.
     */
    struct ImportResult
    {
        size_t                   m_added {0};   ///< Accounts created.
        size_t                   m_skipped {0}; ///< Accounts that already existed, left alone.
        std::vector<std::string> m_problems;    ///< Lines that could not be imported, and why.
    };

    /**
     * @brief Opens the accounts a configuration names.
     * @param configurationFile The broker configuration the accounts belong to.
     * @param usersFile         The users file, when one was named on the command line. Empty lets the
     *                          configuration decide, as a broker start does.
     * @throws Exception when the configuration cannot be read, or the accounts cannot be opened.
     */
    AccountAdmin(const std::filesystem::path& configurationFile, const std::filesystem::path& usersFile);

    AccountAdmin(const AccountAdmin&) = delete;
    AccountAdmin(AccountAdmin&&) = delete;
    AccountAdmin& operator=(const AccountAdmin&) = delete;
    AccountAdmin& operator=(AccountAdmin&&) = delete;

    ~AccountAdmin();

    /**
     * @brief Creates an account.
     * @throws Exception when the name is empty or taken, or the password is too weak.
     */
    void add(const std::string& username, const std::string& password);

    /**
     * @brief Replaces the password of an existing account.
     *
     * The plain password is hashed by the accounts themselves, so an account given its password
     * here is stored exactly as one given it through the interface.
     *
     * @throws Exception when there is no such account, or the password is too weak.
     */
    void changePassword(const std::string& username, const std::string& password);

    /**
     * @brief Removes an account.
     *
     * The last account able to administer the broker is refused here for the same reason the
     * interface refuses it: the way back is the interface, and it would be gone with the account.
     *
     * @throws Exception when there is no such account, or it is the last administrator.
     */
    void remove(const std::string& username);

    /// Every account name, sorted, without passwords.
    [[nodiscard]] std::vector<std::string> usernames() const;

    /**
     * @brief Adds the accounts of a Mosquitto-style password file.
     *
     * The file is read with the parser the import screen uses - `username:verifier` per line, `$7$`
     * PBKDF2 verifiers copied as they are, clear-text lines hashed on the way in. Accounts that
     * already exist are skipped rather than replaced: a password file is not an authority over an
     * account somebody has since changed here.
     */
    ImportResult importPasswordFile(const std::filesystem::path& file);

    /// What an export wrote, and what it had to leave out.
    struct ExportResult
    {
        size_t m_written {0};         ///< Accounts written.
        size_t m_withoutPassword {0}; ///< Accounts that cannot sign in, and so have nothing to write.
    };

    /**
     * @brief Writes every account to a password file, in the same shape importPasswordFile reads.
     *
     * The verifiers are written as they are stored. That is a file this tool and another XMQ node
     * can read, not one mosquitto_passwd can: the XMQ verifier is its own format.
     */
    ExportResult exportPasswordFile(const std::filesystem::path& file) const;

    /// Where the accounts live, for a message: the database, or the users file.
    [[nodiscard]] std::string location() const;

private:
    std::unique_ptr<Settings> m_settings;
};

} // namespace xmq
