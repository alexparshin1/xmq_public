/*
╔══════════════════════════════════════════════════════════════════════════════╗
║                       XMQ Message QUEUE                                      ║
╟──────────────────────────────────────────────────────────────────────────────╢
║  copyright            © 1999-2026 by Alexey Parshin                          ║
║  email                alexeyp@gmail.com                                      ║
║  code review                                                                 ║
╟──────────────────────────────────────────────────────────────────────────────╢
║  This Source Code Form is subject to the terms of the Mozilla Public         ║
║  License, v. 2.0. If a copy of the MPL was not distributed with this         ║
║  file, You can obtain one at https://mozilla.org/MPL/2.0/.                   ║
╚══════════════════════════════════════════════════════════════════════════════╝
*/

#include "UserManager.h"

#include "AdminPermissions.h"
#include "PasswordHash.h"
#include <algorithm>
#include <ranges>
#include <set>
#include <sptk5/JWT.h>

using namespace std;
using namespace sptk;
using namespace xmq;

namespace {
const String key256("Error: The encryption key is not defined");
}

UserManager::UserManager(OnChangeEvent onChange)
    : m_onChange(std::move(onChange))
{
}

UserManager::UserManager(const UserManager& other)
    : m_users(other.m_users)
    , m_passwords(other.m_passwords)
    , m_onChange(other.m_onChange)
{
}

void UserManager::loadConfiguration(CAuthentication& authentication, bool& changed)
{
    m_passwords.clear();
    m_users.clear();

    m_allowAnonymous = authentication.m_allow_anonymous;
    m_iterations = authentication.m_password_iterations.isNull()
                       ? PasswordHash::defaultIterations
                       : authentication.m_password_iterations.asInteger();

    setMissingIds(authentication.m_users, changed);

    for (auto& user: authentication.m_users)
    {
        if (user.m_is_enabled.isNull())
        {
            user.m_is_enabled = true;
        }

        // What is stored is a verifier, and what was stored before this version was a JWT with the
        // password inside it in clear text. An account still in the old form is converted here, on
        // the one reading that can still see the password - so an existing installation needs
        // nobody to choose a new password, and afterwards there is nothing left to convert.
        if (!PasswordHash::isHashed(user.m_password.asString()))
        {
            if (const auto legacy = legacyPassword(String(user.m_password.asString())))
            {
                // An empty one is not a password to convert: it is the account whose password has
                // never been set, which the first-start administrator is, and hashing it would
                // give that account a verifier for the empty string - so an empty password would
                // then let anyone in through the very door that state exists to hold open only
                // for whoever is at the machine.
                user.m_password = legacy->empty() ? String() : PasswordHash::hash(*legacy, m_iterations);
                changed = true;
            }
            else
            {
                // Neither a verifier nor a password anyone can read. Left as it is, which
                // authenticates nobody: replacing it would set a password nobody chose.
                CERR("The stored password of '" << user.m_username.asString()
                                                << "' cannot be read, so that account cannot sign in");
            }
        }

        m_users[user.m_id] = user;
        m_passwords[user.m_username] = {user.m_id, user.m_password.asString()};
    }

    m_verificationCache.sizeFor(m_passwords.size());
}

std::optional<String> UserManager::legacyPassword(const String& stored)
{
    if (stored.empty())
    {
        // An account whose password has never been set, which is a state of its own - see
        // authenticate() - and not something to convert.
        return {};
    }

    try
    {
        JWT jwt;
        jwt.set_alg(JWT::Algorithm::HS256, key256);
        jwt.decode(stored.c_str(), key256);
        return String(jwt.get("password").asString());
    }
    catch (const Exception&)
    {
        return {};
    }
}

bool UserManager::authenticate(const std::string& username, const std::string& password) const
{
    return authenticateWithOutcome(username, password) == AuthOutcome::Allowed;
}

UserManager::AuthOutcome UserManager::authenticateWithOutcome(const std::string& username,
                                                              const std::string& password) const
{
    if (username.empty())
    {
        const shared_lock lock(m_mutex);
        return m_allowAnonymous ? AuthOutcome::Allowed : AuthOutcome::AnonymousRefused;
    }

    // Asked before anything is locked. Verifying a password is 1.13 ms here at 10000 iterations -
    // 884 a second on one core - against thousands of connections a second on the CONNECT path, so
    // this is what makes a costed KDF affordable at all. Caching the *account* would not: the
    // record is in memory either way and the cost is the arithmetic.
    switch (m_verificationCache.look(username, password))
    {
        case VerificationCache::Answer::Allowed:
            return AuthOutcome::Allowed;
        case VerificationCache::Answer::Refused:
            // A remembered refusal is always a wrong password: a name that is not here is never
            // remembered, so it cannot be what this is.
            return AuthOutcome::BadCredentials;
        case VerificationCache::Answer::Unknown:
            break;
    }

    const auto verifier = [&]() -> std::string
    {
        const shared_lock lock(m_mutex);
        const auto        iterator = m_passwords.find(username);
        return iterator == m_passwords.end() ? std::string() : iterator->second.m_password;
    }();

    // An account with no password is one whose password has never been set, and nothing may be
    // authenticated against it - least of all an empty password, which is what a client that sent
    // no password at all arrives with. The freshly installed administrator is such an account,
    // and it is admitted by the configuration interface alone, which is bound to the loopback
    // address for exactly as long as that is true. A name that is not here reads the same way, and
    // neither is remembered: a map lookup is nanoseconds, and remembering names nobody has would
    // let anyone fill the table by inventing them.
    if (verifier.empty())
    {
        return AuthOutcome::NoAccount;
    }

    // Verified with the lock released. It was held across this before, so every connection stopped
    // every account edit for a millisecond, and stopped every other connection reading the map.
    const auto allowed = PasswordHash::verify(password, verifier);

    // Refusals too. Otherwise a client sending wrong passwords costs a full KDF each time, which is
    // a way to spend the broker's cores from outside; a corrected password is a different entry and
    // is verified properly, so this delays no repair.
    m_verificationCache.remember(username, password, allowed);

    // A verifier from another broker - Mosquitto's $7$, or an older cost - is replaced now, while
    // the clear password is in hand. This is the only moment it ever is, and doing it later would
    // mean asking somebody for a password that already works.
    if (allowed && PasswordHash::needsRehash(verifier, passwordIterations()))
    {
        const auto upgraded = PasswordHash::hash(password, passwordIterations());
        const unique_lock lock(m_mutex);
        const auto        passwordIt = m_passwords.find(username);
        if (passwordIt != m_passwords.end() && passwordIt->second.m_password == verifier)
        {
            const auto userIt = m_users.find(passwordIt->second.m_id);
            if (userIt != m_users.end())
            {
                auto updated = userIt->second;
                updated.m_password = upgraded;
                try
                {
                    // The database first: if it cannot be written, the old verifier still works and
                    // the memory must keep agreeing with what is stored.
                    storeUserUnlocked(updated);
                }
                catch (const Exception&)
                {
                    return allowed ? AuthOutcome::Allowed : AuthOutcome::BadCredentials;
                }
                userIt->second = std::move(updated);
            }
            passwordIt->second.m_password = upgraded;
            m_verificationCache.remember(username, password, true);
        }
    }

    return allowed ? AuthOutcome::Allowed : AuthOutcome::BadCredentials;
}

bool UserManager::hasPassword(const std::string& username) const
{
    const shared_lock lock(m_mutex);

    const auto iterator = m_passwords.find(username);
    return iterator != m_passwords.end() && !iterator->second.m_password.empty();
}

int UserManager::passwordIterations() const
{
    return m_iterations > 0 ? m_iterations : PasswordHash::defaultIterations;
}

WSArray<CUser> UserManager::getUsers(const String& regexFilter, const bool scramblePasswords) const
{
    shared_ptr<RegularExpression> filter;
    if (!regexFilter.empty() && regexFilter != ".*")
    {
        filter = make_shared<RegularExpression>(regexFilter);
    }

    WSArray<CUser> users("users");

    for (const auto& user: views::values(m_users))
    {
        if (!filter || filter->matches(user.m_username.asString()))
        {
            if (scramblePasswords)
            {
                CUser userCopy(user);
                userCopy.m_password = "*****";
                users.push_back(userCopy);
            }
            else
            {
                users.push_back(user);
            }
        }
    }

    return users;
}

string UserManager::makeUserToken(const string_view username, const string_view password, const string_view department,
                                  const string_view company, const DateTime& expires)
{
    JWT          jwt;
    stringstream token;

    jwt.set("iat", static_cast<int>(time(nullptr)));
    jwt.set("iss", "settings");
    jwt.set("exp", expires);
    jwt.set("password", password.data());
    jwt.set_alg(JWT::Algorithm::HS256, key256);

    const auto& info = jwt.grants.root()->pushNode("info");
    info->set("username", username);
    info->set("department", department);
    info->set("company", company);

    jwt.encode(token);

    return token.str();
}

CUser UserManager::prepareUserUnlocked(const CUser& user, const int64_t userId) const
{
    const String given = user.m_password;

    String verifier;
    if (m_passwords.contains(user.m_username.asString()) && given.starts_with("*") && given.ends_with("*"))
    {
        // The password came back masked, meaning "keep the one already stored". What is kept is
        // the verifier itself: there is no password here to hash again, and that is the point.
        verifier = m_passwords.at(user.m_username).m_password;
    }
    else if (PasswordHash::isHashed(given))
    {
        // Already a verifier - an account being written back as it was read.
        verifier = given;
    }
    else if (!given.empty())
    {
        // Judged here, where somebody has just chosen it. A password that arrives from elsewhere -
        // migrated from an older broker's accounts file, or generated for the cluster account -
        // never reaches this branch: it is already a verifier by then, and refusing it would break
        // an installation that worked yesterday.
        PasswordHash::refuseIfWeak(given);
        verifier = PasswordHash::hash(given, m_iterations > 0 ? m_iterations : PasswordHash::defaultIterations);
    }
    // An empty password stays empty, and is a state of its own: an account whose password has
    // never been set, which authenticate() admits nobody against. See the comment there.

    CUser modifiedUser = user;
    modifiedUser.m_id.setInt64(userId);
    modifiedUser.m_is_enabled = user.m_is_enabled.isNull() ? true : user.m_is_enabled.asBool();
    modifiedUser.m_password = verifier;
    // Membership is not kept here. It lives in the database, where it can be asked about from
    // either end, and a copy in this record would be one that nothing keeps up to date.
    modifiedUser.m_groups.clear();
    return modifiedUser;
}

void UserManager::rememberUserUnlocked(const CUser& user)
{
    const auto userId = static_cast<uint64_t>(user.m_id.asInt64());
    m_passwords[user.m_username.asString()] = {userId, user.m_password.asString()};
    m_users[userId] = user;
}

[[maybe_unused]] CUser UserManager::getUser(const uint64_t id)
{
    shared_lock lock(m_mutex);

    const auto iterator = m_users.find(id);
    if (iterator == m_users.end())
    {
        throw Exception("User doesn't exist: id=" + to_string(id));
    }

    return iterator->second;
}

CUser UserManager::findUser(const string& username)
{
    shared_lock lock(m_mutex);

    auto sameUsername = [&username](const CUser& user)
    {
        return user.m_username.asString() == username;
    };

    const auto iterator = ranges::find_if(views::values(m_users), sameUsername);
    if (iterator == views::values(m_users).end())
    {
        throw Exception("User doesn't exist: " + username);
    }

    return *iterator;
}

bool UserManager::hasUser(const string& username) const
{
    const shared_lock lock(m_mutex);

    return m_passwords.contains(username);
}

void UserManager::addUser(const CUser& user)
{
    unique_lock lock(m_mutex);

    if (m_passwords.contains(user.m_username.asString()))
    {
        throw Exception("User already exists: " + user.m_username.asString());
    }

    if (!user.m_id.isNull() && m_users.contains(user.m_id.asInt64()))
    {
        throw Exception("User id already exists: " + to_string(user.m_id.asInt64()));
    }

    const auto userId = user.m_id.isNull() ? nextSerialId() : user.m_id.asInteger();
    auto       prepared = prepareUserUnlocked(user, userId);
    if (!prepared.m_is_enabled.asBool())
    {
        // Disabling the last one able to administer the broker leads where deleting it does, so it
        // is refused in the same way. Any other account, including the one named admin, may be
        // disabled while somebody else can still administer.
        refuseIfLastAdministratorUnlocked(String(prepared.m_username.asString()));
    }

    if (m_store)
    {
        std::vector<int64_t> groupIds;
        if (const auto defaultGroup = m_store->findGroup(String(string(UserStore::defaultGroupName))))
        {
            groupIds.push_back(defaultGroup->m_id);
        }

        // The new account and its Default membership commit together; a database failure leaves
        // memory as it was.
        const UserStore::User record {.m_id = prepared.m_id.asInt64(),
                                      .m_username = prepared.m_username.asString(),
                                      .m_password = prepared.m_password.asString(),
                                      .m_enabled = prepared.m_is_enabled.asBool(),
                                      .m_updatedBy = "interface"};
        const auto storedId = m_store->addUserWithGroups(record, groupIds);
        prepared.m_id.setInt64(storedId);
        observeSerialId(static_cast<uint64_t>(storedId));
    }

    rememberUserUnlocked(prepared);
    m_verificationCache.forget();
    m_onChange();
}

void UserManager::addUserWithGroups(const CUser& user, const Strings& groupNames)
{
    unique_lock lock(m_mutex);

    if (m_passwords.contains(user.m_username.asString()))
    {
        throw Exception("User already exists: " + user.m_username.asString());
    }
    if (!user.m_id.isNull() && m_users.contains(user.m_id.asInt64()))
    {
        throw Exception("User id already exists: " + to_string(user.m_id.asInt64()));
    }

    const auto userId = user.m_id.isNull() ? nextSerialId() : user.m_id.asInteger();
    auto       prepared = prepareUserUnlocked(user, userId);
    if (!prepared.m_is_enabled.asBool())
    {
        refuseIfLastAdministratorUnlocked(String(prepared.m_username.asString()));
    }

    // Unknown names are refused before the account exists, so a rejected request leaves neither
    // an account nor a partial membership behind.
    const auto groupIds = resolveGroupsUnlocked(groupNames);

    const UserStore::User record {.m_id = prepared.m_id.asInt64(),
                                  .m_username = prepared.m_username.asString(),
                                  .m_password = prepared.m_password.asString(),
                                  .m_enabled = prepared.m_is_enabled.asBool(),
                                  .m_updatedBy = "interface"};
    const auto storedId = m_store->addUserWithGroups(record, groupIds);
    prepared.m_id.setInt64(storedId);
    observeSerialId(static_cast<uint64_t>(storedId));

    rememberUserUnlocked(prepared);
    m_verificationCache.forget();
    m_onChange();
}

void UserManager::modifyUser(const CUser& user)
{
    unique_lock lock(m_mutex);

    auto userId = user.m_id.asInt64();
    if (userId == 0)
    {
        // User id is not defined, search for username instead
        if (const auto iterator = m_passwords.find(user.m_username.asString());
            iterator != m_passwords.end())
        {
            userId = static_cast<int64_t>(iterator->second.m_id);
        }
    }

    if (!m_users.contains(userId))
    {
        throw Exception("User doesn't exists: " + user.m_username.asString());
    }

    auto prepared = prepareUserUnlocked(user, userId);
    if (!prepared.m_is_enabled.asBool())
    {
        // Disabling the last one able to administer the broker is refused before either copy of
        // the account changes.
        refuseIfLastAdministratorUnlocked(prepared.m_username);
    }

    if (m_store)
    {
        // The database first: if it cannot be written, the old account stays in memory too.
        storeUserUnlocked(prepared);
    }
    rememberUserUnlocked(prepared);
    m_verificationCache.forget();
    m_onChange();
}

void UserManager::modifyUserWithGroups(const CUser& user, const Strings& groupNames)
{
    unique_lock lock(m_mutex);

    auto userId = user.m_id.asInt64();
    if (userId == 0)
    {
        if (const auto iterator = m_passwords.find(user.m_username.asString());
            iterator != m_passwords.end())
        {
            userId = static_cast<int64_t>(iterator->second.m_id);
        }
    }
    if (!m_users.contains(userId))
    {
        throw Exception("User doesn't exists: " + user.m_username.asString());
    }

    auto prepared = prepareUserUnlocked(user, userId);
    if (!prepared.m_is_enabled.asBool())
    {
        refuseIfLastAdministratorUnlocked(prepared.m_username);
    }

    // Validate the membership before either the account or its membership is written. A list that
    // omits Administrators must not take the last enabled administrator out of the group, and an
    // unknown group name must not leave the account half changed.
    if (ranges::find(groupNames, String(string(UserStore::administratorsGroupName))) == groupNames.end())
    {
        refuseIfLastAdministratorUnlocked(prepared.m_username);
    }
    const auto groupIds = resolveGroupsUnlocked(groupNames);

    const UserStore::User record {.m_id = prepared.m_id.asInt64(),
                                  .m_username = prepared.m_username.asString(),
                                  .m_password = prepared.m_password.asString(),
                                  .m_enabled = prepared.m_is_enabled.asBool(),
                                  .m_updatedBy = "interface"};
    m_store->updateUserWithGroups(record, groupIds);

    rememberUserUnlocked(prepared);
    m_verificationCache.forget();
    m_onChange();
}

void UserManager::removeUser(const CUser& user)
{
    unique_lock lock(m_mutex);

    refuseIfLastAdministratorUnlocked(String(user.m_username.asString()));

    auto userId = user.m_id.asInt64();
    if (userId == 0)
    {
        const auto iterator = m_passwords.find(user.m_username.asString());
        if (iterator == m_passwords.end())
        {
            throw Exception("User doesn't exists: " + user.m_username.asString());
        }
        userId = static_cast<int64_t>(iterator->second.m_id);
    }
    if (!m_users.contains(userId))
    {
        throw Exception("User doesn't exists: id=" + user.m_username.asString());
    }

    m_passwords.erase(user.m_username);
    m_users.erase(user.m_id);

    if (m_store)
    {
        m_store->removeUser(userId);
    }

    m_verificationCache.forget();
    m_onChange();
}

void UserManager::allowAnonymous(const bool allow)
{
    unique_lock lock(m_mutex);

    m_allowAnonymous = allow;
    m_verificationCache.forget();
    m_onChange();
}

bool UserManager::isAllowAnonymous() const
{
    return m_allowAnonymous;
}

void UserManager::useStore(std::shared_ptr<UserStore> store)
{
    {
        const unique_lock lock(m_mutex);
        m_store = std::move(store);
    }
    reload();
}

bool UserManager::hasStore() const
{
    const shared_lock lock(m_mutex);
    return m_store != nullptr;
}

std::shared_ptr<UserStore> UserManager::store() const
{
    const shared_lock lock(m_mutex);
    return m_store;
}

void UserManager::reload()
{
    const auto store = [this]
    {
        const shared_lock lock(m_mutex);
        return m_store;
    }();

    if (!store)
    {
        return;
    }

    // Read outside the lock: this is a database, and holding the lock that authenticate() needs
    // across a network round trip would stop every connection for the length of it.
    const auto stored = store->users();

    std::map<uint64_t, CUser>                    users;
    std::map<std::string, UserInfo, std::less<>> passwords;
    uint64_t lastId = 0;
    for (const auto& user: stored)
    {
        CUser entry;
        entry.m_id.setInt64(user.m_id);
        entry.m_username = user.m_username;
        entry.m_password = user.m_password;
        entry.m_is_enabled = user.m_enabled;

        users[static_cast<uint64_t>(user.m_id)] = entry;
        passwords[user.m_username] = {static_cast<uint64_t>(user.m_id), user.m_password};
        lastId = std::max(lastId, static_cast<uint64_t>(user.m_id));
    }

    const unique_lock lock(m_mutex);
    observeSerialId(lastId);
    m_users = std::move(users);
    m_passwords = std::move(passwords);
    m_verificationCache.sizeFor(m_passwords.size());
}

void UserManager::refreshUser(const string& username)
{
    const auto store = [this]
    {
        const shared_lock lock(m_mutex);
        return m_store;
    }();
    if (!store)
    {
        return;
    }

    // Read the shared database before taking the lock needed by CONNECT authentication.
    const auto stored = store->findUser(username);
    const unique_lock lock(m_mutex);
    if (const auto old = m_passwords.find(username); old != m_passwords.end())
    {
        m_users.erase(old->second.m_id);
        m_passwords.erase(old);
    }
    if (stored)
    {
        CUser entry;
        entry.m_id.setInt64(stored->m_id);
        entry.m_username = stored->m_username;
        entry.m_password = stored->m_password;
        entry.m_is_enabled = stored->m_enabled;
        m_users[static_cast<uint64_t>(stored->m_id)] = entry;
        m_passwords[stored->m_username] = {static_cast<uint64_t>(stored->m_id), stored->m_password};
        observeSerialId(static_cast<uint64_t>(stored->m_id));
    }
    m_verificationCache.sizeFor(m_passwords.size());
}

void UserManager::storeUserUnlocked(const CUser& user) const
{
    if (!m_store)
    {
        return;
    }

    const UserStore::User record {.m_id = user.m_id.asInt64(),
                                  .m_username = user.m_username.asString(),
                                  .m_password = user.m_password.asString(),
                                  .m_enabled = user.m_is_enabled.asBool(),
                                  .m_updatedBy = "interface"};

    if (m_store->findUser(record.m_username))
    {
        m_store->updateUser(record);
    }
    else
    {
        m_store->addUser(record);
    }
}

void UserManager::replaceStoredAccounts()
{
    const unique_lock lock(m_mutex);

    if (!m_store)
    {
        return;
    }

    std::set<String> wanted;
    for (const auto& user: views::values(m_users))
    {
        wanted.insert(String(user.m_username.asString()));
        storeUserUnlocked(user);
    }

    for (const auto& stored: m_store->users())
    {
        if (!wanted.contains(stored.m_username))
        {
            m_store->removeUser(stored.m_id);
        }
    }
}

namespace {

/// The database or nothing: groups exist only there, and pretending otherwise would let the
/// screen appear to work on a broker whose accounts are still in a file.
const char* noStoreMessage = "Groups need the accounts to be kept in a database";

} // namespace

std::vector<int64_t> UserManager::resolveGroupsUnlocked(const Strings& groupNames) const
{
    if (!m_store)
    {
        throw Exception(noStoreMessage);
    }

    // Every name is looked up before anything is changed, so that a list with one bad name in it
    // leaves the account and its membership as they were rather than half applied.
    std::map<String, int64_t> wanted;
    for (const auto& name: groupNames)
    {
        if (name.empty())
        {
            continue;
        }
        const auto group = m_store->findGroup(name);
        if (!group)
        {
            throw Exception("Group doesn't exist: " + name);
        }
        wanted[name] = group->m_id;
    }

    std::vector<int64_t> groupIds;
    groupIds.reserve(wanted.size());
    for (const auto& [name, id]: wanted)
    {
        (void) name;
        groupIds.push_back(id);
    }
    return groupIds;
}

void UserManager::addGroup(const String& name)
{
    const unique_lock lock(m_mutex);

    if (!m_store)
    {
        throw Exception(noStoreMessage);
    }
    m_store->addGroup({.m_name = name, .m_updatedBy = "interface"});
}

bool UserManager::hasGroup(const std::string& name) const
{
    const shared_lock lock(m_mutex);

    if (!m_store)
    {
        return name == std::string(UserStore::administratorsGroupName) ||
               name == std::string(UserStore::defaultGroupName);
    }
    return m_store->findGroup(String(name.c_str())).has_value();
}

void UserManager::setGroupPermissions(const String& name, const Strings& permissions)
{
    const unique_lock lock(m_mutex);

    if (!m_store)
    {
        throw Exception(noStoreMessage);
    }
    const auto group = m_store->findGroup(name);
    if (!group)
    {
        throw Exception("Group doesn't exist: " + name);
    }
    if (name == String(string(UserStore::administratorsGroupName)))
    {
        throw Exception("The Administrators group always has every permission and cannot be changed");
    }

    std::set<std::string> wanted;
    for (const auto& permission: permissions)
    {
        const std::string value(permission.c_str());
        if (value.empty())
        {
            continue;
        }
        if (!admin_permissions::isValid(value))
        {
            throw Exception("Unknown administrative permission: " + value);
        }
        wanted.insert(value);
    }

    auto updated = *group;
    updated.m_permissions = std::move(wanted);
    updated.m_updatedBy = "interface";
    m_store->setGroupPermissions(updated);
}

void UserManager::removeGroup(const String& name)
{
    const unique_lock lock(m_mutex);

    if (!m_store)
    {
        throw Exception(noStoreMessage);
    }

    const auto group = m_store->findGroup(name);
    if (!group)
    {
        throw Exception("Group doesn't exist: " + name);
    }

    if (name == String(string(UserStore::administratorsGroupName)) &&
        !enabledAdministratorsUnlocked().empty())
    {
        // Removing the group empties it, which is every administrator at once - the same end as
        // the other three ways of getting there, reached in one step.
        throw Exception("The Administrators group cannot be removed while anybody is in it: "
                        "the broker would be left with nobody able to administer it");
    }

    m_store->removeGroup(group->m_id);
}

WSArray<CUserGroup> UserManager::getGroups() const
{
    const shared_lock lock(m_mutex);

    WSArray<CUserGroup> groups("list");
    if (!m_store)
    {
        return groups;
    }

    for (const auto& group: m_store->groups())
    {
        CUserGroup entry;
        entry.m_id.setInt64(group.m_id);
        entry.m_name = group.m_name;
        const auto effective = group.m_name == String(string(UserStore::administratorsGroupName))
                                   ? admin_permissions::all()
                                   : group.m_permissions;
        for (const auto& permission: effective)
        {
            WSString value;
            value = permission.c_str();
            entry.m_permissions.push_back(std::move(value));
        }
        groups.push_back(std::move(entry));
    }
    return groups;
}

bool UserManager::isAdministrator(const std::string& username) const
{
    const shared_lock lock(m_mutex);

    if (!m_store)
    {
        // No database, so no groups: the accounts are still in a file, and the only account that
        // could administer anything there is the one the setup path admits.
        return username == "admin";
    }

    const auto user = m_store->findUser(username);
    if (!user)
    {
        return false;
    }

    for (const auto& group: m_store->groupsOfUser(user->m_id))
    {
        if (group.m_name == String(string(UserStore::administratorsGroupName)))
        {
            return true;
        }
    }
    return false;
}

std::set<std::string> UserManager::permissionsOf(const std::string& username) const
{
    const shared_lock lock(m_mutex);

    if (!m_store)
    {
        // No database, so no groups: the only account that can administer anything in a users
        // file is the setup administrator, as isAdministrator() has always answered.
        return username == "admin" ? admin_permissions::all() : std::set<std::string>{};
    }

    const auto user = m_store->findUser(String(username.c_str()));
    if (!user)
    {
        return {};
    }

    std::set<std::string> permissions;
    for (const auto& group: m_store->groupsOfUser(user->m_id))
    {
        if (group.m_name == String(string(UserStore::administratorsGroupName)))
        {
            return admin_permissions::all();
        }
        permissions.insert(group.m_permissions.begin(), group.m_permissions.end());
    }
    return permissions;
}

bool UserManager::hasPermission(const std::string& username, const std::string_view permission) const
{
    const auto permissions = permissionsOf(username);
    return permissions.contains(std::string(permission));
}

std::set<std::string> UserManager::permissionsForGroups(const Strings& groupNames) const
{
    const shared_lock lock(m_mutex);

    std::set<std::string> permissions;
    for (const auto& rawName: groupNames)
    {
        const std::string name(rawName.c_str());
        if (!m_store)
        {
            if (name == std::string(UserStore::administratorsGroupName))
            {
                return admin_permissions::all();
            }
            continue;
        }
        if (const auto group = m_store->findGroup(String(name.c_str())))
        {
            if (group->m_name == String(string(UserStore::administratorsGroupName)))
            {
                return admin_permissions::all();
            }
            permissions.insert(group->m_permissions.begin(), group->m_permissions.end());
        }
    }
    return permissions;
}

Strings UserManager::groupsOf(const std::string& username) const
{
    const shared_lock lock(m_mutex);

    Strings names;
    if (!m_store)
    {
        return names;
    }

    const auto user = m_store->findUser(username);
    if (!user)
    {
        return names;
    }

    for (const auto& group: m_store->groupsOfUser(user->m_id))
    {
        names.push_back(group.m_name);
    }
    return names;
}

void UserManager::setGroupsOf(const std::string& username, const Strings& groupNames)
{
    const unique_lock lock(m_mutex);

    if (!m_store)
    {
        throw Exception(noStoreMessage);
    }

    const auto wantedNames = groupNames;
    if (ranges::find(wantedNames, String(string(UserStore::administratorsGroupName))) == wantedNames.end())
    {
        // On its way out of Administrators, which for the last enabled one of them is the same as
        // taking administration away from everybody.
        refuseIfLastAdministratorUnlocked(String(username));
    }

    const auto user = m_store->findUser(username);
    if (!user)
    {
        throw Exception("User doesn't exist: " + username);
    }

    const auto groupIds = resolveGroupsUnlocked(wantedNames);
    // The old membership and the new one commit together, so a database failure cannot leave the
    // account in a subset of the groups it had and the groups it was given.
    m_store->setUserGroups(user->m_id, groupIds);
}

std::vector<String> UserManager::enabledAdministratorsUnlocked() const
{
    std::vector<String> administrators;
    if (!m_store)
    {
        return administrators;
    }

    const auto group = m_store->findGroup(String(string(UserStore::administratorsGroupName)));
    if (!group)
    {
        return administrators;
    }

    for (const auto& member: m_store->usersInGroup(group->m_id))
    {
        if (member.m_enabled)
        {
            administrators.push_back(member.m_username);
        }
    }
    return administrators;
}

void UserManager::refuseIfLastAdministratorUnlocked(const String& username) const
{
    if (!m_store)
    {
        return;
    }

    const auto administrators = enabledAdministratorsUnlocked();
    if (administrators.size() != 1 || administrators.front() != username)
    {
        return;
    }

    throw Exception("'" + username + "' is the only enabled administrator, and a broker nobody "
                                     "can administer cannot be undone from here. Give somebody else "
                                     "administrative rights first.");
}
