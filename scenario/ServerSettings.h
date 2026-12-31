/*
╔══════════════════════════════════════════════════════════════════════════════╗
║                       XMQ Message Queue                                      ║
║  copyright            © 1999-2026 by Alexey Parshin                          ║
║  email                alexeyp@gmail.com                                      ║
╟──────────────────────────────────────────────────────────────────────────────╢
║  This Source Code Form is subject to the terms of the Mozilla Public         ║
║  License, v. 2.0. If a copy of the MPL was not distributed with this         ║
║  file, You can obtain one at https://mozilla.org/MPL/2.0/.                   ║
╚══════════════════════════════════════════════════════════════════════════════╝
*/

#pragma once

#include <sptk5/Exception.h>
#include <sptk5/xdoc/Node.h>

#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace xmq {
namespace scn {

/// One named set of settings: the values a scenario names with ${VAR}.
struct Profile
{
    std::string name;
    std::map<std::string, std::string> values;
};

/// The settings file: the profile xmq_scn uses plus every profile the file holds.
/// One profile, "Default", always exists; the editor refuses to delete it.
struct SettingsFile
{
    std::string currentProfile;
    std::vector<Profile> profiles;

    /// The profile `currentProfile` names, or nullptr when the name is missing.
    [[nodiscard]] const Profile* current() const;

    /// The profile named `name`, or nullptr when there is no such profile.
    [[nodiscard]] const Profile* find(const std::string& name) const;
};

/**
 * @brief Server settings for scenario files: the variables a scenario names with ${VAR}.
 *
 * The shipped scenario files under share/xmq are never edited; a scenario says what it needs
 * ("hostname": "${SERVER1_HOST}") and the person supplies the values in one of three places,
 * highest first:
 *
 *  1. the process environment (NAME=value),
 *  2. the settings file ~/.config/xmq/xmq_runner/<name> (or $XDG_CONFIG_HOME/xmq/...), a JSON
 *     object with a "current_profile" name and a "profiles" array; <name> is
 *     $XMQ_SCN_SETTINGS_FILE when it names a plain file, "xmq_scn.settings" otherwise. The
 *     profile is --profile NAME, else $XMQ_SCN_PROFILE, else the file's current_profile,
 *  3. a ${VAR:-default} written in the scenario itself.
 *
 * This unit holds the settings-file reader, the whole-server URI parser and the substitution
 * pass over an xdoc::Document, so xmq_scn and xmq_runner share one set of rules and messages.
 */
class ServerSettings final
{
public:
    /**
     * @brief The settings file name: $XMQ_SCN_SETTINGS_FILE when it names a plain file, or
     *        "xmq_scn.settings" otherwise. A value that is empty or contains path separators
     *        is not a name and falls back to the default.
     */
    [[nodiscard]] static std::string settingsFileName();

    /**
     * @brief The settings file: $XDG_CONFIG_HOME/xmq/xmq_runner/<settingsFileName()>, or
     *        ~/.config/xmq/xmq_runner/<settingsFileName()> when XDG_CONFIG_HOME is not set.
     */
    [[nodiscard]] static std::filesystem::path settingsFile();

    /**
     * @brief The user scenario directory, beside the settings file: ~/.config/xmq/xmq_runner/.
     */
    [[nodiscard]] static std::filesystem::path userScenarioDirectory();

    /**
     * @brief Read the current profile of the settings file into a map of name to value.
     *
     * A missing or empty file yields an empty map for the default selection - not an error: a
     * scenario that names no variable runs fine without the file. When a profile is requested,
     * a missing file or an unknown profile is an error naming the file and the profile. A file
     * that exists but is not the JSON profiles object throws an exception naming the file and
     * the problem (house style: object, variable, why). The flat pre-profiles format is no
     * longer accepted.
     */
    [[nodiscard]] static std::map<std::string, std::string> load(const std::filesystem::path& file,
                                                                 const std::string& profile = {});

    /**
     * @brief Read the settings file at settingsFile(), or an empty map when it is missing.
     */
    [[nodiscard]] static std::map<std::string, std::string> loadDefault(const std::string& profile = {});

    /**
     * @brief Read the settings file and resolve it to the whole profiles structure.
     *
     * A missing or empty file yields a Default profile with no values, the current one: an
     * empty set of settings, not an error. A file whose profiles are broken - including a file
     * still in the old flat format - throws an exception naming the file and the problem.
     *
     * @throws sptk::Exception naming the file, the profile and the problem.
     */
    [[nodiscard]] static SettingsFile loadProfiles(const std::filesystem::path& file);

    /**
     * @brief Write the settings file in the profiles format, mode 600.
     *
     * The file is written atomically enough for a person editing one file: it is created in
     * place, mode 600 before any secret value reaches it. Existing content is never preserved
     * beyond the profiles in `data` - callers pass the whole file.
     *
     * @throws sptk::Exception naming the file and the problem.
     */
    static void writeProfiles(const std::filesystem::path& file, const SettingsFile& data);

    /**
     * @brief Resolve one variable the way a scenario file's ${VAR} does.
     *
     * @param name        Variable name, without the ${}.
     * @param settings    Values from the settings file.
     * @param defaultValue The ${VAR:-default} text, when the scenario gave one.
     * @return the value; when nothing defines the variable, nullopt.
     */
    [[nodiscard]] static std::optional<std::string> resolve(const std::string& name,
                                                            const std::map<std::string, std::string>& settings,
                                                            const std::optional<std::string>& defaultValue);

    /**
     * @brief A whole-server URI: [user:password@]host:port.
     */
    struct Server
    {
        std::string hostname;
        std::string username;
        std::string password;
        int         port {0};
    };

    /**
     * @brief Parse a whole-server URI, as SERVER1=user:Secret#123@thinker10:1883.
     *
     * Split at the last '@' before the final ':'-port; the port is the text after the last ':'
     * in the host part. Username and password are everything before the '@', split at its first
     * ':'. '#' and '/' are literal in the password - this is not RFC 3986 parsing.
     *
     * @throws sptk::Exception naming the value and the expected form.
     */
    [[nodiscard]] static Server parseServerUri(const std::string& uri);

    /**
     * @brief A server object expanded from a whole-server URI variable.
     *
     * ${SERVER1} used as the whole value of a `server` field, or as one element of a `servers`
     * array, expands to {hostname, port, username, password}. A field-level variable
     * SERVER1_HOST/SERVER1_PORT/SERVER1_USERNAME/SERVER1_PASSWORD, when defined, overrides the
     * URI's corresponding part; the rest of the URI stands.
     *
     * @param fileLabel How to name the scenario file in messages, e.g. "x.scn".
     * @param path      How to name the server in messages, e.g. "publishers.server".
     * @throws sptk::Exception when the variable is not defined or the value is not a URI.
     */
    [[nodiscard]] static sptk::xdoc::SNode expandServerUri(const std::string& uri,
                                                           const std::map<std::string, std::string>& settings,
                                                           const std::string& fileLabel,
                                                           const std::string& path);

    /**
     * @brief Substitute every ${VAR} in the scenario document.
     *
     * Rewrites the string values at the paths a scenario may parameterise - server objects,
     * server array elements, id_prefix, protocol_version, client_count, qos, connect/keep-alive
     * and parameter fields - and only those: a topic or a comment that legitimately contains
     * ${...} is left alone. The values come from resolve(): environment, then settings file,
     * then the ${VAR:-default} in the document. A path whose ${VAR} is defined nowhere throws
     * an exception naming the path, the variable and where to set it.
     *
     * @param doc         The parsed scenario document; its string values are rewritten in place.
     * @param settings    Values from the settings file.
     * @param fileLabel   How to name the file in messages, e.g. "x.scn".
     */
    static void apply(sptk::xdoc::SNode& doc,
                      const std::map<std::string, std::string>& settings,
                      const std::string& fileLabel);

    /**
     * @brief Substitute in the document, reading the settings file at settingsFile().
     */
    static void apply(sptk::xdoc::SNode& doc, const std::string& fileLabel);
};

} // namespace scn
} // namespace xmq