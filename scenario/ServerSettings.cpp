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

#include "ServerSettings.h"

#include <sptk5/Buffer.h>
#include <sptk5/Exception.h>
#include <sptk5/xdoc/Document.h>

#include <charconv>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <set>
#include <sstream>

#include <sys/stat.h>
#ifdef _WIN32
#include <io.h>
#else
#include <pwd.h>
#include <unistd.h>
#endif

using namespace std;
namespace fs = filesystem;

namespace xmq {
namespace scn {

namespace {

/// True when the text is written as a ${VAR} or ${VAR:-default} reference.
bool looksLikeReference(const string& value)
{
    return value.size() >= 4 && value.starts_with("${") && value.ends_with('}');
}

/// Split a ${...} reference into its name and the :-default text, if it has one.
/// @return false when the text is not a well-formed reference.
bool splitReference(const string& value, string& name, optional<string>& defaultValue)
{
    defaultValue.reset();
    if (value.size() < 4 || !value.starts_with("${") || value.back() != '}')
    {
        return false;
    }
    const auto body = value.substr(2, value.size() - 3);
    if (body.empty())
    {
        return false;
    }
    const auto separator = body.find(":-");
    if (separator == string::npos)
    {
        name = body;
        return true;
    }
    name = body.substr(0, separator);
    if (name.empty())
    {
        return false;
    }
    defaultValue = body.substr(separator + 2);
    return true;
}

/// The immediate child of `parent` named `name`, or nullptr. Never recursive: a recursive
/// findFirst("server") on the document root would pick up publishers.server and label it "server".
sptk::xdoc::SNode findChild(const sptk::xdoc::SNode& parent, const char* name)
{
    return parent ? parent->findFirst(name, sptk::xdoc::SearchMode::ImmediateChild) : nullptr;
}

/// Parse a decimal int32 with full range check; never throws std::out_of_range (which the
/// scenario CLI would not catch).
bool parseInt32(const string& text, int32_t& value)
{
    if (text.empty())
    {
        return false;
    }
    const auto* begin = text.data();
    const auto* end = begin + text.size();
    const auto [ptr, ec] = std::from_chars(begin, end, value);
    return ec == std::errc() && ptr == end;
}

/// The message from a library with control characters folded to spaces, so a diagnostic stays
/// on one printable line.
string singleLine(string message)
{
    for (char& character: message)
    {
        const auto byte = static_cast<unsigned char>(character);
        if (byte < 0x20 || byte == 0x7f)
        {
            character = ' ';
        }
    }
    while (!message.empty() && message.back() == ' ')
    {
        message.pop_back();
    }
    return message;
}

/// The 1-based line on which JSON key `name` appears, for settings-file diagnostics.

/// The children of the array node `array` (an empty vector when it is not an array).
const sptk::xdoc::Node::Nodes& arrayItems(const sptk::xdoc::SNode& array)
{
    static const sptk::xdoc::Node::Nodes empty;
    if (array && array->type() == sptk::xdoc::Node::Type::Array)
    {
        return array->nodes();
    }
    return empty;
}

/// Resolve a reference and rewrite `node` to its value. A JSON number is never a reference and
/// is never reached here; a JSON string is substituted as a string, and when the field is a
/// known numeric one (port, client_count, ...) the substituted value is re-parsed so the node
/// becomes a number again, per the brief.
/// @throws sptk::Exception naming the path, the variable and where to set it.
void substituteNode(const sptk::xdoc::SNode& node,
                    const string& fileLabel,
                    const string& path,
                    const map<string, string>& settings,
                    bool numeric = false)
{
    if (node->type() != sptk::xdoc::Node::Type::Text && node->type() != sptk::xdoc::Node::Type::Number)
    {
        return; // Objects, arrays, booleans and nulls have nothing to substitute.
    }

    const auto text = string(node->getString());
    if (!looksLikeReference(text))
    {
        return;
    }

    string            name;
    optional<string> defaultValue;
    if (!splitReference(text, name, defaultValue))
    {
        throw sptk::Exception("Scenario file '" + fileLabel + "': " + path + ": '" + text + "' is not a valid ${VAR} reference.");
    }

    const auto value = ServerSettings::resolve(name, settings, defaultValue);
    if (!value.has_value())
    {
        throw sptk::Exception("Scenario file '" + fileLabel + "': " + path + ": variable ${" + name +
                               "} is not defined; set it in " + ServerSettings::settingsFile().string() +
                               " (xmq_runner, F6 Settings) or in the environment.");
    }

    // A JSON string at a numeric field is substituted, then re-parsed: the node becomes a
    // number, or the variable's value is rejected with one clean error line.
    if (numeric)
    {
        int32_t number = 0;
        if (!parseInt32(*value, number))
        {
            throw sptk::Exception("Scenario file '" + fileLabel + "': " + path + ": variable ${" + name +
                                   "} value '" + *value + "' is not a valid integer.");
        }
        const bool isPort = path.size() >= 5 && path.compare(path.size() - 5, 5, ".port") == 0;
        if (isPort && (number < 1 || number > 65535))
        {
            throw sptk::Exception("Scenario file '" + fileLabel + "': " + path + ": variable ${" + name +
                                   "} port " + to_string(number) + " is outside 1..65535.");
        }
        node->set(number);
    }
    else
    {
        node->set(value->c_str());
    }
}

/// Rewrite the server object `server` in place: its four fields are substituted individually
/// (field-level variables and ${VAR:-default} defaults), and a whole-server URI reference is
/// expanded into the four fields with field-level overrides applied on top.
void substituteServer(const sptk::xdoc::SNode& server, const string& fileLabel, const string& path, const map<string, string>& settings)
{
    if (server == nullptr)
    {
        return;
    }

    // A whole-server URI: the server node itself is a ${VAR} naming a URI, so the node becomes
    // the object the URI expands to. clear() drops the reference value; the type is set to
    // Object so the four fields land in a real object.
    if (server->type() == sptk::xdoc::Node::Type::Text)
    {
        const auto text = string(server->getString());
        if (looksLikeReference(text))
        {
            const auto expanded = ServerSettings::expandServerUri(text, settings, fileLabel, path);
            server->clear();
            server->type(sptk::xdoc::Node::Type::Object);
            for (const auto& field: expanded->nodes())
            {
                server->pushNode(field);
            }
            return;
        }
    }

    if (const auto hostname = findChild(server, "hostname"); hostname != nullptr)
    {
        substituteNode(hostname, fileLabel, path + ".hostname", settings);
    }
    if (const auto port = findChild(server, "port"); port != nullptr)
    {
        substituteNode(port, fileLabel, path + ".port", settings, true);
    }
    if (const auto username = findChild(server, "username"); username != nullptr)
    {
        substituteNode(username, fileLabel, path + ".username", settings);
    }
    if (const auto password = findChild(server, "password"); password != nullptr)
    {
        substituteNode(password, fileLabel, path + ".password", settings);
    }
}

/// Substitute in one element of a servers array.
void substituteServerArray(const sptk::xdoc::SNode& servers, const string& fileLabel, const string& path, const map<string, string>& settings)
{
    auto index = 0;
    for (const auto& server: arrayItems(servers))
    {
        substituteServer(server, fileLabel, path + "[" + to_string(index) + "]", settings);
        ++index;
    }
}

/// Substitute in the parameters object: the numeric load-test knobs and the persistence URI.
void substituteParameters(const sptk::xdoc::SNode& parameters, const string& fileLabel, const string& path, const map<string, string>& settings)
{
    if (parameters == nullptr)
    {
        return;
    }
    // Numeric fields are re-parsed after substitution; the persistence fields are strings
    // (mode enum, database URI) and expected_message_latency is xsd:string too.
    for (const auto& [field, numeric]: {
             pair {string {"message_count"}, true},
             pair {string {"duration_sec"}, true},
             pair {string {"payload_size"}, true},
             pair {string {"connection_rate"}, true},
             pair {string {"keep_alive_sec"}, true},
             pair {string {"publish_rate"}, true},
             pair {string {"max_inflight_messages"}, true},
             pair {string {"expected_connect_latency"}, false},
             pair {string {"expected_message_latency"}, false},
             pair {string {"persistence"}, false},
             pair {string {"persistence_database_uri"}, false}})
    {
        if (const auto value = findChild(parameters, field.c_str()); value != nullptr)
        {
            substituteNode(value, fileLabel, path + "." + field, settings, numeric);
        }
    }
}

/// Substitute in one client group: id_prefix, protocol_version, client_count, qos and servers.
void substituteClientGroup(const sptk::xdoc::SNode& group, const string& fileLabel, const string& path, const map<string, string>& settings)
{
    if (group == nullptr)
    {
        return;
    }
    for (const char* field: {"id_prefix", "protocol_version", "client_count", "qos"})
    {
        if (const auto value = findChild(group, field); value != nullptr)
        {
            const bool numeric = sptk::String(field) == "protocol_version" ||
                                 sptk::String(field) == "client_count" ||
                                 sptk::String(field) == "qos";
            substituteNode(value, fileLabel, path + "." + field, settings, numeric);
        }
    }
    if (const auto server = findChild(group, "server"); server != nullptr)
    {
        substituteServer(server, fileLabel, path + ".server", settings);
    }
    if (const auto servers = findChild(group, "servers"); servers != nullptr)
    {
        substituteServerArray(servers, fileLabel, path + ".servers", settings);
    }
}

} // namespace

string ServerSettings::settingsFileName()
{
    const char* value = getenv("XMQ_SCN_SETTINGS_FILE");
    if (value == nullptr)
    {
        return "xmq_scn.settings";
    }
    const string name(value);
    if (name.empty() || name == "." || name == "..")
    {
        return "xmq_scn.settings";
    }
    if (name.find_first_of("/\\") != string::npos)
    {
        return "xmq_scn.settings";
    }
    return name;
}

fs::path ServerSettings::settingsFile()
{
    return userScenarioDirectory() / settingsFileName();
}

fs::path ServerSettings::userScenarioDirectory()
{
    if (const char* xdgConfig = getenv("XDG_CONFIG_HOME"); xdgConfig != nullptr && *xdgConfig != '\0')
    {
        return fs::path(xdgConfig) / "xmq" / "xmq_runner";
    }
    string home;
#ifdef _WIN32
    if (const char* value = getenv("USERPROFILE"); value != nullptr && *value != '\0')
    {
        home = value;
    }
    else if (const char* value = getenv("HOME"); value != nullptr && *value != '\0')
    {
        home = value;
    }
#else
    if (const char* value = getenv("HOME"); value != nullptr && *value != '\0')
    {
        home = value;
    }
    else if (const passwd* entry = getpwuid(getuid()); entry != nullptr && entry->pw_dir != nullptr)
    {
        home = entry->pw_dir;
    }
#endif
    return fs::path(home) / ".config" / "xmq" / "xmq_runner";
}

map<string, string> ServerSettings::load(const fs::path& file, const string& profile)
{
    string selected = profile;
    if (selected.empty())
    {
        if (const char* env = getenv("XMQ_SCN_PROFILE"); env != nullptr && *env != '\0')
        {
            selected = env;
        }
    }

    error_code ec;
    if (!fs::exists(file, ec))
    {
        if (selected.empty())
        {
            return {}; // Missing file: the scenario may name no variable at all.
        }
        throw sptk::Exception(file.string() + ": settings file not found for profile \"" + selected + "\".");
    }

    const auto fileData = loadProfiles(file);
    const auto* chosen = selected.empty() ? fileData.current() : fileData.find(selected);
    if (chosen == nullptr)
    {
        throw sptk::Exception(file.string() + ": profile \"" + selected + "\" is not found.");
    }
    return chosen->values;
}

const Profile* SettingsFile::current() const
{
    for (const auto& profile: profiles)
    {
        if (profile.name == currentProfile)
        {
            return &profile;
        }
    }
    return nullptr;
}

const Profile* SettingsFile::find(const std::string& name) const
{
    for (const auto& profile: profiles)
    {
        if (profile.name == name)
        {
            return &profile;
        }
    }
    return nullptr;
}

SettingsFile ServerSettings::loadProfiles(const fs::path& file)
{
    error_code ec;
    if (!fs::exists(file, ec))
    {
        // Missing file: an empty set, kept as a Default profile the editor can fill in.
        SettingsFile data;
        data.currentProfile = "Default";
        data.profiles.push_back({"Default", {}});
        return data;
    }

    sptk::Buffer buffer;
    buffer.loadFromFile(file);

    // An empty file (or one holding only whitespace) is the same empty set as a missing file:
    // xmq_runner seeds it on first start, while xmq_scn must keep running plain scenarios.
    if (buffer.bytes() == 0)
    {
        SettingsFile data;
        data.currentProfile = "Default";
        data.profiles.push_back({"Default", {}});
        return data;
    }
    const string rawText(buffer.c_str(), buffer.bytes());
    if (rawText.find_first_not_of(" \t\r\n\f\v") == string::npos)
    {
        SettingsFile data;
        data.currentProfile = "Default";
        data.profiles.push_back({"Default", {}});
        return data;
    }

    sptk::xdoc::Document doc;
    try
    {
        doc.load(buffer);
    }
    catch (const sptk::Exception& e)
    {
        throw sptk::Exception(file.string() + ": " + singleLine(e.message()));
    }
    catch (const exception& e)
    {
        throw sptk::Exception(file.string() + ": " + singleLine(e.what()));
    }

    const auto& root = doc.root();
    if (root == nullptr || root->type() != sptk::xdoc::Node::Type::Object)
    {
        throw sptk::Exception(file.string() + ": expected a JSON object of profiles.");
    }

    const auto profilesNode = findChild(root, "profiles");
    if (profilesNode == nullptr)
    {
        throw sptk::Exception(file.string() + ": \"profiles\" is missing; expected the profiles format (save the settings from xmq_runner).");
    }

    if (profilesNode->type() != sptk::xdoc::Node::Type::Array)
    {
        throw sptk::Exception(file.string() + ": \"profiles\" is not an array.");
    }

    const auto currentName = findChild(root, "current_profile");
    string current {"Default"};
    if (currentName != nullptr)
    {
        if (currentName->type() != sptk::xdoc::Node::Type::Text)
        {
            throw sptk::Exception(file.string() + ": \"current_profile\" is not a string.");
        }
        current = string(currentName->getString());
    }

    SettingsFile data;
    data.currentProfile = current;
    set<string> seen;
    for (size_t index = 0; index < profilesNode->nodes().size(); ++index)
    {
        const auto& profileNode = profilesNode->nodes()[index];
        const auto where = "profile " + to_string(index + 1);
        if (profileNode->type() != sptk::xdoc::Node::Type::Object)
        {
            throw sptk::Exception(file.string() + ": " + where + " is not an object.");
        }
        const auto nameNode = findChild(profileNode, "name");
        if (nameNode == nullptr)
        {
            throw sptk::Exception(file.string() + ": " + where + " has no name.");
        }
        if (nameNode->type() != sptk::xdoc::Node::Type::Text)
        {
            throw sptk::Exception(file.string() + ": " + where + ": name is not a string.");
        }
        Profile profile {string(nameNode->getString()), {}};
        if (profile.name.empty())
        {
            throw sptk::Exception(file.string() + ": " + where + ": name is empty.");
        }
        if (!seen.insert(profile.name).second)
        {
            throw sptk::Exception(file.string() + ": " + where + ": duplicate profile name \"" + profile.name + "\".");
        }
        for (const auto& node: profileNode->nodes())
        {
            if (string(node->getName()) == "name")
            {
                continue;
            }
            if (node->type() != sptk::xdoc::Node::Type::Text)
            {
                throw sptk::Exception(file.string() + ": " + where + " (" + profile.name + "): " +
                                       string(node->getName()) + " is not a string.");
            }
            profile.values.insert_or_assign(string(node->getName()), string(node->getString()));
        }
        data.profiles.push_back(move(profile));
    }

    if (data.profiles.empty())
    {
        throw sptk::Exception(file.string() + ": profiles is an empty array; a Default profile is required.");
    }

    // The Default profile is the one that can never be removed; it is required.
    bool hasDefault = false;
    for (const auto& profile: data.profiles)
    {
        if (profile.name == "Default")
        {
            hasDefault = true;
            break;
        }
    }
    if (!hasDefault)
    {
        throw sptk::Exception(file.string() + ": Default profile is missing.");
    }

    bool hasCurrent = false;
    for (const auto& profile: data.profiles)
    {
        if (profile.name == data.currentProfile)
        {
            hasCurrent = true;
            break;
        }
    }
    if (!hasCurrent)
    {
        // current_profile names a profile that is gone: fall back to Default, the one that
        // always exists, the way the filesystem never guesses a path.
        data.currentProfile = "Default";
    }

    return data;
}

namespace {

string jsonEscape(const string& text)
{
    string escaped;
    for (const char ch: text)
    {
        switch (ch)
        {
            case '"': escaped += "\\\""; break;
            case '\\': escaped += "\\\\"; break;
            case '\n': escaped += "\\n"; break;
            case '\r': escaped += "\\r"; break;
            case '\t': escaped += "\\t"; break;
            default: escaped += ch; break;
        }
    }
    return escaped;
}

} // namespace

void ServerSettings::writeProfiles(const fs::path& file, const SettingsFile& data)
{
    if (data.profiles.empty())
    {
        throw sptk::Exception(file.string() + ": profiles is empty; a Default profile is required.");
    }
    {
        bool hasDefault = false;
        for (const auto& profile: data.profiles)
        {
            if (profile.name == "Default")
            {
                hasDefault = true;
                break;
            }
        }
        if (!hasDefault)
        {
            throw sptk::Exception(file.string() + ": Default profile is missing.");
        }
    }

    ostringstream text;
    text << "{\n";
    text << "  \"current_profile\": \"" << jsonEscape(data.currentProfile) << "\",\n";
    text << "  \"profiles\": [";
    for (size_t index = 0; index < data.profiles.size(); ++index)
    {
        const auto& profile = data.profiles[index];
        text << (index == 0 ? "\n" : ",\n");
        text << "    {\n";
        text << "      \"name\": \"" << jsonEscape(profile.name) << "\"";
        bool first = true;
        for (const auto& [name, value]: profile.values)
        {
            text << (first ? ",\n" : ",\n");
            first = false;
            text << "      \"" << jsonEscape(name) << "\": \"" << jsonEscape(value) << "\"";
        }
        text << "\n    }";
    }
    text << "\n  ]\n}\n";

    error_code parentError;
    if (!fs::exists(file.parent_path(), parentError))
    {
        fs::create_directories(file.parent_path(), parentError);
    }
    auto* output = fopen(file.string().c_str(), "wb");
    if (output == nullptr)
    {
        throw sptk::Exception(file.string() + ": " + string(strerror(errno)));
    }
#ifndef _WIN32
    fchmod(fileno(output), 0600);
#endif
    const auto bytes = text.str();
    const bool written = fwrite(bytes.data(), 1, bytes.size(), output) == bytes.size();
    const bool closed = fclose(output) == 0;
    if (!written || !closed)
    {
        throw sptk::Exception(file.string() + ": cannot finish writing (disk full or unwritable?).");
    }
#ifndef _WIN32
    chmod(file.c_str(), 0600);
#endif
}

map<string, string> ServerSettings::loadDefault(const string& profile)
{
    return load(settingsFile(), profile);
}

optional<string> ServerSettings::resolve(const string& name,
                                         const map<string, string>& settings,
                                         const optional<string>& defaultValue)
{
    // A variable that is set in the environment wins, even when its value is the empty string.
    if (const char* env = getenv(name.c_str()); env != nullptr)
    {
        return string(env);
    }
    if (const auto it = settings.find(name); it != settings.end())
    {
        return it->second;
    }
    return defaultValue;
}

ServerSettings::Server ServerSettings::parseServerUri(const string& uri)
{
    Server server;

    // Split at the last '@' before the final ':'-port; when there is no '@', the whole value is
    // the host part (no credentials at all).
    const auto lastAt = uri.rfind('@');
    const auto credentials = lastAt == string::npos ? string {} : uri.substr(0, lastAt);
    const auto hostPart = lastAt == string::npos ? uri : uri.substr(lastAt + 1);

    const auto lastColon = hostPart.rfind(':');
    int32_t port = 0;
    if (lastColon == string::npos || lastColon + 1 == hostPart.size() ||
        !parseInt32(hostPart.substr(lastColon + 1), port) || port < 1 || port > 65535)
    {
        throw sptk::Exception("cannot parse \"" + uri + "\"; expected [user:password@]host:port.");
    }
    server.port = port;
    server.hostname = hostPart.substr(0, lastColon);
    if (server.hostname.empty())
    {
        throw sptk::Exception("cannot parse \"" + uri + "\"; expected [user:password@]host:port.");
    }

    const auto firstColon = credentials.find(':');
    if (firstColon == string::npos)
    {
        server.username = credentials;
    }
    else
    {
        server.username = credentials.substr(0, firstColon);
        server.password = credentials.substr(firstColon + 1);
    }

    return server;
}

sptk::xdoc::SNode ServerSettings::expandServerUri(const string& uri,
                                                  const map<string, string>& settings,
                                                  const string& fileLabel,
                                                  const string& path)
{
    string            name;
    optional<string> defaultValue;
    if (!splitReference(uri, name, defaultValue))
    {
        throw sptk::Exception("Scenario file '" + fileLabel + "': " + path + ": '" + uri + "' is not a valid ${VAR} reference.");
    }

    const auto value = resolve(name, settings, defaultValue);
    if (!value.has_value())
    {
        throw sptk::Exception("Scenario file '" + fileLabel + "': " + path + ": variable ${" + name +
                               "} is not defined; set it in " + ServerSettings::settingsFile().string() +
                               " (xmq_runner, F6 Settings) or in the environment.");
    }

    Server server;
    try
    {
        server = parseServerUri(*value);
    }
    catch (const sptk::Exception& e)
    {
        // Name where the bad value came from: the settings file (and variable) when it lives
        // there, otherwise the environment or the scenario reference.
        string origin;
        if (getenv(name.c_str()) != nullptr)
        {
            origin = "environment variable ${" + name + "}";
        }
        else if (settings.find(name) != settings.end())
        {
            origin = settingsFile().string() + ": " + name;
        }
        else
        {
            origin = "Scenario file '" + fileLabel + "': " + path + " (${" + name + "})";
        }
        throw sptk::Exception(origin + ": " + e.message());
    }

    // Field-level variables override the URI's corresponding part; the rest of the URI stands.
    auto host = resolve(name + "_HOST", settings, nullopt).value_or(server.hostname);
    auto port = server.port;
    if (const auto portValue = resolve(name + "_PORT", settings, nullopt); portValue.has_value())
    {
        int32_t overridePort = 0;
        if (!parseInt32(*portValue, overridePort) || overridePort < 1 || overridePort > 65535)
        {
            throw sptk::Exception("Scenario file '" + fileLabel + "': " + path + ": variable ${" + name +
                                   "_PORT} value '" + *portValue + "' is not a port in 1..65535.");
        }
        port = overridePort;
    }
    auto username = resolve(name + "_USERNAME", settings, nullopt).value_or(server.username);
    auto password = resolve(name + "_PASSWORD", settings, nullopt).value_or(server.password);

    auto node = sptk::xdoc::Node::createNode("", sptk::xdoc::Node::Type::Object);
    node->pushValue("hostname", sptk::String(host));
    node->pushValue("port", sptk::Variant(static_cast<int32_t>(port)));
    // Host in the WSDL requires all four elements; an empty credential is an empty string, not
    // an omitted element.
    node->pushValue("username", sptk::String(username));
    node->pushValue("password", sptk::String(password));
    return node;
}

void ServerSettings::apply(sptk::xdoc::SNode& doc, const string& fileLabel)
{
    apply(doc, loadDefault(), fileLabel);
}

void ServerSettings::apply(sptk::xdoc::SNode& doc,
                           const map<string, string>& settings,
                           const string& fileLabel)
{
    if (doc == nullptr)
    {
        return;
    }

    // The scenario's own name, type and comments are never substituted: a topic or a comment
    // that legitimately contains ${...} is left alone, and the engine validates the type after.
    // The substitution paths are enumerated, not walked blindly, for exactly that reason.

    if (const auto server = findChild(doc, "server"); server != nullptr)
    {
        substituteServer(server, fileLabel, "server", settings);
    }

    if (const auto publishers = findChild(doc, "publishers"); publishers != nullptr)
    {
        substituteClientGroup(publishers, fileLabel, "publishers", settings);
    }
    if (const auto subscribers = findChild(doc, "subscribers"); subscribers != nullptr)
    {
        substituteClientGroup(subscribers, fileLabel, "subscribers", settings);
    }

    if (const auto parameters = findChild(doc, "parameters"); parameters != nullptr)
    {
        substituteParameters(parameters, fileLabel, "parameters", settings);
    }
}

} // namespace scn
} // namespace xmq