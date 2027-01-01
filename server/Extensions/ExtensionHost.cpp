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

#include "ExtensionHost.h"
#include "server/Settings/ConfigurationStore.h"
#include "server/Subscription/RetainedMessages.h"

#include <sptk5/RegularExpression.h>
#include <sptk5/xdoc/Document.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <format>
#include <fstream>
#include <ranges>
#include <utility>

#ifndef _WIN32
#include <dlfcn.h>
#else
#include <windows.h>
#endif

using namespace std;
using namespace sptk;
using namespace xmq;

namespace {

/// A fragment file has to be a single file name, so the slash in an identity becomes a dash.
string fragmentStem(string_view identity)
{
    string stem(identity);
    ranges::replace(stem, '/', '-');
    return stem;
}

/// A declaration whose name ends in `.*` describes a family of keys, not one field. No key can be
/// literally `group.*`, so the suffix is unambiguous; the dot keeps `group` from matching
/// `grouping`.
bool isSettingFamily(string_view name)
{
    return name.size() > 2 && name.ends_with(".*");
}

/// The declaration a configured key belongs to, when its name is one of a family's keys.
const xmq_setting* settingFamilyOf(const xmq_setting* settings, size_t count, string_view name)
{
    if (settings == nullptr)
    {
        return nullptr;
    }
    for (size_t at = 0; at < count; ++at)
    {
        const auto* declared = settings[at].name;
        if (declared == nullptr || !isSettingFamily(declared))
        {
            continue;
        }
        const auto prefix = string_view(declared).substr(0, strlen(declared) - 1);
        if (name.size() > prefix.size() && name.starts_with(prefix))
        {
            return &settings[at];
        }
    }
    return nullptr;
}

/// One declared setting as the interface sees it, with the actual key and value filled in. For a
/// family, the declaration supplies the presentation and the configured key supplies the name.
ExtensionHost::SettingDescription describedSetting(const xmq_setting& declared, string name,
                                                   const string* value, bool familyMember = false)
{
    ExtensionHost::SettingDescription setting;
    setting.m_name = std::move(name);
    setting.m_label = declared.label == nullptr ? setting.m_name : declared.label;
    if (familyMember)
    {
        // A family's label says what the key means, not which subject it belongs to. Without the
        // key, four "Members of this group" fields are indistinguishable in the form.
        setting.m_label += " (" + setting.m_name + ")";
    }
    setting.m_description = declared.description == nullptr ? "" : declared.description;
    setting.m_type = static_cast<xmq_setting_type>(declared.type);
    setting.m_defaultValue = declared.default_value == nullptr ? "" : declared.default_value;
    setting.m_choices = declared.choices == nullptr ? "" : declared.choices;
    setting.m_pattern = declared.pattern == nullptr ? "" : declared.pattern;
    setting.m_required = declared.required != 0;
    if (value != nullptr)
    {
        setting.m_value = *value;
    }
    return setting;
}

/// Required settings the extension declared but one configuration does not hold. A configuration
/// that needs an endpoint cannot answer anything until it has one, so enabling an extension loads
/// its configurations but starts none of them; applying the settings starts the configuration.
vector<string> missingRequiredSettings(const xmq_extension* table, const map<string, string>& settings)
{
    vector<string> missing;
    if (table == nullptr || table->settings == nullptr)
    {
        return missing;
    }
    for (size_t at = 0; at < table->setting_count; ++at)
    {
        const auto& declared = table->settings[at];
        if (declared.name == nullptr || declared.required == 0)
        {
            continue;
        }
        const auto held = settings.find(declared.name);
        if (held == settings.end() || held->second.empty())
        {
            missing.push_back(declared.name);
        }
    }
    return missing;
}

string joinNames(const vector<string>& names)
{
    string joined;
    for (const auto& name: names)
    {
        joined += (joined.empty() ? string{} : ", ") + name;
    }
    return joined;
}

bool nodeIsIdentity(const xdoc::Node::SNode& node, string_view identity)
{
    const auto [name, extensionInstance] = ExtensionHost::splitIdentity(identity);
    return String(node->getString("name")).trim() == name &&
           String(node->getString("extension_instance")).trim() == extensionInstance;
}

/// The message tap of an extension, or nothing when the table was built before the field existed.
/// struct_size is the whole reason reading an appended field is safe: an extension from ABI 1.0
/// simply does not have this one, and reading past its table would be reading somebody else's.
const xmq_message_tap* messageTapOf(const xmq_extension& table)
{
    if (table.struct_size < offsetof(xmq_extension, message_tap) + sizeof(table.message_tap))
    {
        return nullptr;
    }
    return table.message_tap;
}

/// The enhanced authenticator of an extension, on the same terms as the taps: an extension built
/// before this field existed simply does not have it.
const xmq_enhanced_authenticator* enhancedAuthenticatorOfTable(const xmq_extension& table)
{
    if (table.struct_size < offsetof(xmq_extension, enhanced_authenticator) +
                             sizeof(table.enhanced_authenticator))
    {
        return nullptr;
    }
    return table.enhanced_authenticator;
}

/// The periodic-recheck authenticator of an extension, on the same terms: an extension built
/// before this field existed simply does not have it.
const xmq_recheck_authenticator* recheckAuthenticatorOfTable(const xmq_extension& table)
{
    if (table.struct_size < offsetof(xmq_extension, recheck_authenticator) +
                             sizeof(table.recheck_authenticator))
    {
        return nullptr;
    }
    return table.recheck_authenticator;
}

/// The log tap of an extension, on the same terms: an extension built before the field existed
/// simply does not have it.
const xmq_log_tap* logTapOf(const xmq_extension& table)
{
    if (table.struct_size < offsetof(xmq_extension, log_tap) + sizeof(table.log_tap))
    {
        return nullptr;
    }
    return table.log_tap;
}

/// The starting points an extension declares, if it is new enough to declare any. An empty name or
/// an entry without values is skipped rather than shown as a choice that does nothing.
void describePresets(const xmq_extension& table, vector<ExtensionHost::PresetDescription>& into)
{
    if (table.struct_size < offsetof(xmq_extension, presets) + sizeof(table.presets) ||
        table.presets == nullptr)
    {
        return;
    }
    for (size_t at = 0; at < table.preset_count; ++at)
    {
        const auto& declared = table.presets[at];
        if (declared.name == nullptr || declared.values == nullptr)
        {
            continue;
        }
        ExtensionHost::PresetDescription preset;
        preset.m_name = declared.name;
        preset.m_label = declared.label == nullptr ? preset.m_name : declared.label;
        preset.m_description = declared.description == nullptr ? "" : declared.description;
        preset.m_choiceSetting = declared.choice_setting == nullptr ? "" : declared.choice_setting;
        preset.m_choiceValue = declared.choice_value == nullptr ? "" : declared.choice_value;
        for (size_t valueAt = 0; valueAt < declared.value_count; ++valueAt)
        {
            const auto& value = declared.values[valueAt];
            if (value.name == nullptr)
            {
                continue;
            }
            preset.m_values.emplace_back(value.name, value.value == nullptr ? "" : value.value);
        }
        if (!preset.m_values.empty())
        {
            into.push_back(std::move(preset));
        }
    }
}

/// Counts a call while it is inside an extension, so that switching that extension off waits for it
/// rather than pulling stop() out from under it.
class InFlight
{
public:
    explicit InFlight(std::atomic<int>& counter)
        : m_counter(counter)
    {
        m_counter.fetch_add(1, std::memory_order_acquire);
    }

    ~InFlight()
    {
        m_counter.fetch_sub(1, std::memory_order_release);
    }

    InFlight(const InFlight&) = delete;
    InFlight& operator=(const InFlight&) = delete;

private:
    std::atomic<int>& m_counter;
};

} // namespace

namespace {

#ifndef _WIN32
void* openLibrary(const filesystem::path& path)
{
    // Local, so an extension's symbols cannot satisfy anyone else's undefined ones, and NOW, so a
    // missing symbol is a refusal to load rather than a crash on the first call to it.
    return dlopen(path.string().c_str(), RTLD_NOW | RTLD_LOCAL);
}
void* findSymbol(void* handle, const char* name)
{
    return dlsym(handle, name);
}
void closeLibrary(void* handle)
{
    dlclose(handle);
}
string libraryError()
{
    const char* e = dlerror();
    return e == nullptr ? "unknown error" : e;
}
#else
void* openLibrary(const filesystem::path& path)
{
    // LOAD_WITH_ALTERED_SEARCH_PATH so that an extension's own dependencies are looked for beside
    // it rather than beside xmq_server.exe. An authentication extension ships with its directory
    // client's DLLs, and without this the extension loads only if those are dropped into the
    // broker's own directory - which is how a working extension appears not to exist.
    // The path must be absolute for the flag to mean anything, and the configuration gives one.
    return reinterpret_cast<void*>(
        LoadLibraryExW(absolute(path).wstring().c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH));
}

void* findSymbol(void* handle, const char* name)
{
    return reinterpret_cast<void*>(GetProcAddress(reinterpret_cast<HMODULE>(handle), name));
}

void closeLibrary(void* handle)
{
    FreeLibrary(reinterpret_cast<HMODULE>(handle));
}

string libraryError()
{
    const auto code = GetLastError();
    LPSTR      text = nullptr;
    const auto length =
        FormatMessageA(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
                       FORMAT_MESSAGE_IGNORE_INSERTS,
                       nullptr, code, 0, reinterpret_cast<LPSTR>(&text), 0, nullptr);
    if (length == 0 || text == nullptr)
    {
        return "error " + to_string(code);
    }
    // Windows ends these with a newline, which reads badly in the middle of a log line.
    string message(text, length);
    LocalFree(text);
    while (!message.empty() && (message.back() == '\n' || message.back() == '\r'))
    {
        message.pop_back();
    }
    return message + " (" + to_string(code) + ")";
}
#endif

/// The authenticator an extension declared, or nullptr.
const xmq_authenticator* authenticatorOfTable(const xmq_extension& table)
{
    if ((table.capabilities & XMQ_CAP_AUTHENTICATOR) == 0)
    {
        return nullptr;
    }
    return table.authenticator != nullptr && table.authenticator->authenticate != nullptr
               ? table.authenticator
               : nullptr;
}

/// The authorizer an extension declared, or nullptr.
const xmq_authorizer* authorizerOfTable(const xmq_extension& table)
{
    if ((table.capabilities & XMQ_CAP_AUTHORIZER) == 0)
    {
        return nullptr;
    }
    return table.authorizer != nullptr && table.authorizer->authorize != nullptr ? table.authorizer : nullptr;
}

uint64_t nowMicroseconds()
{
    return static_cast<uint64_t>(
        chrono::duration_cast<chrono::microseconds>(chrono::system_clock::now().time_since_epoch()).count());
}

LogPriority toLogPriority(const xmq_log_priority priority)
{
    using enum LogPriority;
    switch (priority)
    {
        case XMQ_LOG_DEBUG:
            return Debug;
        case XMQ_LOG_INFO:
            return Info;
        case XMQ_LOG_WARNING:
            return Warning;
        case XMQ_LOG_ERROR:
            return Error;
    }
    return Info;
}

} // namespace

ExtensionHost::ExtensionHost(LogEngine& logEngine, string brokerVersion, LocalPublisher publisher)
    : m_logger(logEngine, "[extensions] ")
      , m_localPublisher(std::move(publisher))
      , m_brokerVersion(std::move(brokerVersion))
      , m_logEngine(&logEngine)
{
}

ExtensionHost::~ExtensionHost()
{
    stop();
}

void ExtensionHost::hostLog(void* context, const xmq_log_priority priority, const char* message)
{
    auto* loaded = static_cast<Loaded*>(context);
    if (loaded == nullptr || loaded->m_host == nullptr || message == nullptr)
    {
        return;
    }
    loaded->m_host->m_logger.log(toLogPriority(priority), loaded->label() + ": " + message);

    // Kept so that a call answering only yes or no can still be asked why. Without the extension's
    // own name in front: the caller puts that back when it composes the line.
    if (priority == XMQ_LOG_ERROR)
    {
        const std::scoped_lock lock(loaded->m_lastErrorLock);
        loaded->m_lastError = message;
    }
}

/// The last error this extension logged, and forgets it. Called around one call, so what comes back
/// is what that call said.
std::string ExtensionHost::takeLastError(Loaded& loaded)
{
    const std::scoped_lock lock(loaded.m_lastErrorLock);
    return std::exchange(loaded.m_lastError, std::string{});
}

namespace {

/// Hands a string to an extension the way the ABI says: copied into its buffer, NUL-terminated and
/// cut to fit, with the whole length returned so a caller whose buffer was short can ask again.
int64_t copyOut(const std::string& value, char* buffer, const size_t bufferSize)
{
    if (buffer != nullptr && bufferSize > 0)
    {
        const auto copied = std::min(value.size(), bufferSize - 1);
        std::memcpy(buffer, value.data(), copied);
        buffer[copied] = '\0';
    }
    return static_cast<int64_t>(value.size());
}

} // namespace

int64_t ExtensionHost::hostSetting(void* context, const char* key, char* buffer, const size_t bufferSize)
{
    auto* loaded = static_cast<Loaded*>(context);
    if (loaded == nullptr || key == nullptr)
    {
        return -1;
    }
    // The settings set an extension belongs to is a fact about the configuration, not a key an
    // operator typed. Exports use it in log lines and in the identity of their persistent queue.
    if (std::strcmp(key, "xmq_extension_instance") == 0)
    {
        return copyOut(loaded->m_extensionInstance, buffer, bufferSize);
    }
    std::string value;
    {
        const std::scoped_lock lock(loaded->m_settingsLock);
        const auto             setting = loaded->m_settings.find(key);
        if (setting == loaded->m_settings.end())
        {
            return -1;
        }
        value = setting->second;
    }
    return copyOut(value, buffer, bufferSize);
}

int64_t ExtensionHost::hostUserDatabaseUri(void* context, char* buffer, const size_t bufferSize)
{
    auto* loaded = static_cast<Loaded*>(context);
    if (loaded == nullptr || loaded->m_host == nullptr)
    {
        return -1;
    }
    std::string uri;
    {
        const std::scoped_lock lock(loaded->m_host->m_userDatabaseUriLock);
        uri = loaded->m_host->m_userDatabaseUri;
    }
    // A broker whose accounts are not in a database at all: -1 rather than an empty string, so an
    // extension can tell "nowhere" from "somewhere I could not read".
    return uri.empty() ? -1 : copyOut(uri, buffer, bufferSize);
}

void ExtensionHost::userDatabaseUri(std::string uri)
{
    {
        const std::scoped_lock lock(m_userDatabaseUriLock);
        if (m_userDatabaseUri == uri)
        {
            return;
        }
        m_userDatabaseUri = std::move(uri);
    }

    // The accounts have moved, and an authenticator that asked for the address at start() is still
    // holding a connection to where they used to be. Nothing else would tell it: reloadSettings()
    // only disturbs an extension whose own settings changed, and this address is deliberately not
    // one of those. reload() is the right call here and not accounts_changed() - the store itself
    // is different, so the connection has to be opened again, not a cache dropped.
    for (const auto& loaded: m_loaded)
    {
        if (!loaded->m_started || loaded->m_table == nullptr || loaded->m_table->reload == nullptr)
        {
            continue;
        }
        takeLastError(*loaded);
        if (loaded->m_table->reload(loaded->m_instance) != XMQ_OK)
        {
            const auto reason = takeLastError(*loaded);
            m_logger.error(format("{}: the account database moved and it could not follow{}.",
                                  loaded->m_name, reason.empty() ? "" : ": " + reason));
        }
    }
}

void ExtensionHost::accountsChanged()
{
    for (const auto& loaded: m_loaded)
    {
        if (!loaded->m_started || loaded->m_table == nullptr || loaded->m_table->accounts_changed == nullptr)
        {
            // Caches nothing. Not worth a note anywhere: an extension that does not cache has
            // nothing to forget, and one that authenticates against something the broker does not
            // edit was never going to be told.
            continue;
        }
        loaded->m_table->accounts_changed(loaded->m_instance);
    }
}

xmq_str ExtensionHost::hostBrokerVersion(void* context)
{
    auto* loaded = static_cast<Loaded*>(context);
    if (loaded == nullptr || loaded->m_host == nullptr)
    {
        return {.data = nullptr, .length = 0};
    }
    const auto& version = loaded->m_host->m_brokerVersion;
    return {.data = version.c_str(), .length = version.size()};
}

uint32_t ExtensionHost::attributeBit(const string_view name)
{
    // One bit per name this broker publishes. A name that is not here is one an extension asked for
    // and this broker does not have, which is not an error - it is exactly the case the mechanism
    // exists to make survivable.
    if (name == remoteAddressAttribute)
    {
        return 1U << 0U;
    }
    return 0;
}

bool ExtensionHost::isAttributeWanted(const string_view name) const
{
    const auto bit = attributeBit(name);
    return bit != 0 && (m_wantedAttributes.load(std::memory_order_relaxed) & bit) != 0;
}

void ExtensionHost::hostWantEventAttributes(void* context, const char* names)
{
    auto* loaded = static_cast<Loaded*>(context);
    if (loaded == nullptr || loaded->m_host == nullptr || names == nullptr)
    {
        return;
    }

    uint32_t wanted = 0;
    Strings  unknown;
    for (const auto& name: Strings(String(names), ","))
    {
        const auto trimmed = name.trim();
        if (trimmed.empty())
        {
            continue;
        }
        if (const auto bit = attributeBit(string_view(trimmed.c_str(), trimmed.size()));
            bit != 0)
        {
            wanted |= bit;
        }
        else
        {
            unknown.push_back(trimmed);
        }
    }

    if (!unknown.empty())
    {
        // Said rather than ignored: an extension asking for a name it spelled wrong and one asking
        // for a fact this broker does not publish look identical from inside the extension, and
        // only the log can tell the author which of the two happened.
        loaded->m_host->m_logger.warning(loaded->m_name + ": this broker publishes no event attribute named " +
                                         unknown.join(", ") + ".");
    }

    // Or-ed, never assigned: two extensions may want different things, and the second must not
    // take away what the first asked for.
    loaded->m_host->m_wantedAttributes.fetch_or(wanted, std::memory_order_relaxed);
}

xmq_str ExtensionHost::hostEventAttribute(void* context, const xmq_event* event, const char* name)
{
    auto* loaded = static_cast<Loaded*>(context);
    if (loaded == nullptr || loaded->m_host == nullptr || event == nullptr || name == nullptr)
    {
        return {.data = nullptr, .length = 0};
    }

    // Only for the event being delivered. An extension that kept the pointer and asked afterwards
    // gets nothing, which is the truth: the strings behind it are gone.
    const auto* host = loaded->m_host;
    if (event != host->m_deliveringEvent || host->m_deliveringAttributes == nullptr)
    {
        return {.data = nullptr, .length = 0};
    }

    for (const auto& [attributeName, value]: *host->m_deliveringAttributes)
    {
        if (attributeName == name)
        {
            return {.data = value.c_str(), .length = value.size()};
        }
    }
    return {.data = nullptr, .length = 0};
}

int64_t ExtensionHost::hostTapMessages(void* context, const char* const* filters,
                                       const size_t filterCount, const size_t maxPayload)
{
    auto* loaded = static_cast<Loaded*>(context);
    if (loaded == nullptr || loaded->m_host == nullptr || filters == nullptr || filterCount == 0 ||
        loaded->m_table == nullptr || messageTapOf(*loaded->m_table) == nullptr)
    {
        return -1;
    }

    auto wanted = std::make_shared<const std::vector<std::string>>();
    {
        auto list = std::make_shared<std::vector<std::string>>();
        list->reserve(filterCount);
        for (size_t at = 0; at < filterCount; ++at)
        {
            if (filters[at] == nullptr || *filters[at] == '\0')
            {
                return -1;
            }
            list->push_back(filters[at]);
        }
        wanted = std::move(list);
    }

    {
        const std::scoped_lock lock(loaded->m_tapLock);
        loaded->m_tapFilters = wanted;
        loaded->m_tapMaxPayload = maxPayload == 0 ? std::numeric_limits<size_t>::max() : maxPayload;
    }
    loaded->m_host->m_tapping.store(true, std::memory_order_relaxed);
    loaded->m_host->startTap(*loaded);

    // Said once, at registration: a tap that never delivers is otherwise invisible - it has no
    // thread of its own to be missing from, and nothing is logged when a filter simply matches
    // nothing.
    Strings quoted;
    for (const auto& filter: *wanted)
    {
        quoted.push_back("'" + filter + "'");
    }
    loaded->m_host->m_logger.info(format("{}: tapping messages matching {}{}.", loaded->m_name,
                                         std::string(quoted.join(", ")),
                                         maxPayload == 0 ? std::string{}
                                                         : format(" up to {} bytes", maxPayload)));
    return 0;
}

void ExtensionHost::startTap(Loaded& loaded)
{
    if (loaded.m_tapThread.joinable())
    {
        return;
    }
    {
        const std::scoped_lock lock(loaded.m_tapLock);
        loaded.m_tapStopping = false;
    }
    loaded.m_tapThread = std::thread([this, &loaded] { tapThread(loaded); });
}

void ExtensionHost::stopTap(Loaded& loaded)
{
    {
        const std::scoped_lock lock(loaded.m_tapLock);
        loaded.m_tapStopping = true;
    }
    loaded.m_tapCondition.notify_all();
    if (loaded.m_tapThread.joinable())
    {
        loaded.m_tapThread.join();
    }
    {
        const std::scoped_lock lock(loaded.m_tapLock);
        loaded.m_messagesDropped.fetch_add(loaded.m_tapQueue.size(), std::memory_order_relaxed);
        loaded.m_tapQueue.clear();
    }
}

void ExtensionHost::tapThread(Loaded& loaded)
{
    while (true)
    {
        QueuedMessage message;
        {
            std::unique_lock lock(loaded.m_tapLock);
            loaded.m_tapCondition.wait(lock, [&loaded]
                                       { return loaded.m_tapStopping || !loaded.m_tapQueue.empty(); });
            if (loaded.m_tapQueue.empty() && loaded.m_tapStopping)
            {
                break;
            }
            message = std::move(loaded.m_tapQueue.front());
            loaded.m_tapQueue.pop_front();
        }

        const auto* tap = loaded.m_table == nullptr ? nullptr : messageTapOf(*loaded.m_table);
        if (tap != nullptr && tap->on_message != nullptr)
        {
            const xmq_message view {
                .timestamp_us = message.m_timestampUs,
                .topic = {.data = message.m_topic.c_str(), .length = message.m_topic.size()},
                .payload = {.data = message.m_payload.empty() ? "" : message.m_payload.data(),
                            .length = message.m_payload.size()},
                .client_id = {.data = message.m_clientId.c_str(), .length = message.m_clientId.size()},
                .username = {.data = message.m_username.c_str(), .length = message.m_username.size()},
                .qos = message.m_qos,
                .retain = message.m_retain};
            tap->on_message(loaded.m_instance, &view);
        }
        loaded.m_messagesDelivered.fetch_add(1, std::memory_order_relaxed);
    }
}

void ExtensionHost::publishMessage(const std::string_view clientId, const std::string_view username,
                                   const std::string_view topic, const char* payload,
                                   const size_t payloadSize, const uint8_t qos, const bool retain)
{
    if (!m_tapping.load(std::memory_order_relaxed))
    {
        return;
    }
    const auto* active = m_active.load(std::memory_order_acquire);
    if (active == nullptr)
    {
        return;
    }

    for (Loaded* loaded: *active)
    {
        if (!loaded->m_started)
        {
            continue;
        }
        std::shared_ptr<const std::vector<std::string>> filters;
        size_t                                          maxPayload = 0;
        {
            const std::scoped_lock lock(loaded->m_tapLock);
            filters = loaded->m_tapFilters;
            maxPayload = loaded->m_tapMaxPayload;
        }
        if (!filters || filters->empty() ||
            std::ranges::none_of(*filters, [topic](const std::string& filter)
                                 { return RetainedMessages::matches(filter, topic); }))
        {
            continue;
        }
        if (payloadSize > maxPayload)
        {
            loaded->m_messagesDropped.fetch_add(1, std::memory_order_relaxed);
            continue;
        }

        // The body is copied only now, after the filter matched and the size was accepted: a tap
        // that asked for a narrow topic pays nothing for the rest of the broker's traffic.
        QueuedMessage message;
        message.m_timestampUs = nowMicroseconds();
        message.m_topic = std::string(topic);
        message.m_clientId = std::string(clientId);
        message.m_username = std::string(username);
        message.m_payload.assign(payload, payloadSize);
        message.m_qos = qos;
        message.m_retain = retain ? 1 : 0;

        {
            const std::scoped_lock lock(loaded->m_tapLock);
            if (loaded->m_tapStopping || loaded->m_tapQueue.size() >= MaxQueuedTapMessages)
            {
                loaded->m_messagesDropped.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            loaded->m_tapQueue.push_back(std::move(message));
        }
        loaded->m_tapCondition.notify_one();
    }
}

namespace {

/// The ABI's own scale, which the extension also logs with: 0 debug ... 3 error. The broker's
/// syslog priorities run the other way and have more steps, so they are folded here, once, rather
/// than in every extension that has to compare.
uint32_t extensionLevel(const sptk::LogPriority priority)
{
    switch (priority)
    {
        case sptk::LogPriority::Debug: return XMQ_LOG_DEBUG;
        case sptk::LogPriority::Info:
        case sptk::LogPriority::Notice: return XMQ_LOG_INFO;
        case sptk::LogPriority::Warning: return XMQ_LOG_WARNING;
        default: return XMQ_LOG_ERROR;
    }
}

} // namespace

int64_t ExtensionHost::hostRequestLogs(void* context, const uint32_t minLevel)
{
    auto* loaded = static_cast<Loaded*>(context);
    if (loaded == nullptr || loaded->m_host == nullptr || loaded->m_table == nullptr ||
        logTapOf(*loaded->m_table) == nullptr || minLevel > XMQ_LOG_ERROR)
    {
        return -1;
    }

    {
        const std::scoped_lock lock(loaded->m_logLock);
        loaded->m_logMinLevel = minLevel;
        loaded->m_logWanted = true;
    }
    loaded->m_host->m_logTapping.store(true, std::memory_order_relaxed);
    loaded->m_host->startLogTap(*loaded);

    loaded->m_host->m_logger.info(format("{}: watching the log at level {} and above.",
                                         loaded->m_name, minLevel));
    return 0;
}

void ExtensionHost::startLogTap(Loaded& loaded)
{
    if (loaded.m_logThread.joinable())
    {
        return;
    }
    {
        const std::scoped_lock lock(loaded.m_logLock);
        loaded.m_logStopping = false;
    }
    loaded.m_logThread = std::thread([this, &loaded] { logThread(loaded); });
}

void ExtensionHost::stopLogTap(Loaded& loaded)
{
    {
        const std::scoped_lock lock(loaded.m_logLock);
        loaded.m_logStopping = true;
    }
    loaded.m_logCondition.notify_all();
    if (loaded.m_logThread.joinable())
    {
        loaded.m_logThread.join();
    }
    {
        const std::scoped_lock lock(loaded.m_logLock);
        loaded.m_logsDropped.fetch_add(loaded.m_logQueue.size(), std::memory_order_relaxed);
        loaded.m_logQueue.clear();
    }
}

void ExtensionHost::logThread(Loaded& loaded)
{
    while (true)
    {
        QueuedLogRecord record;
        {
            std::unique_lock lock(loaded.m_logLock);
            loaded.m_logCondition.wait(lock, [&loaded]
                                       { return loaded.m_logStopping || !loaded.m_logQueue.empty(); });
            if (loaded.m_logQueue.empty() && loaded.m_logStopping)
            {
                break;
            }
            record = std::move(loaded.m_logQueue.front());
            loaded.m_logQueue.pop_front();
        }

        const auto* tap = loaded.m_table == nullptr ? nullptr : logTapOf(*loaded.m_table);
        if (tap != nullptr && tap->on_record != nullptr)
        {
            const xmq_log_record view {
                .timestamp_us = record.m_timestampUs,
                .level = record.m_level,
                .subject = {.data = record.m_subject.c_str(), .length = record.m_subject.size()},
                .message = {.data = record.m_message.empty() ? "" : record.m_message.data(),
                            .length = record.m_message.size()}};
            tap->on_record(loaded.m_instance, &view);
        }
        loaded.m_logsDelivered.fetch_add(1, std::memory_order_relaxed);
    }
}

void ExtensionHost::publishLog(const sptk::LogPriority priority, const LogSubject subject,
                               const std::string_view message)
{
    if (!m_logTapping.load(std::memory_order_relaxed))
    {
        return;
    }
    const auto* active = m_active.load(std::memory_order_acquire);
    if (active == nullptr)
    {
        return;
    }

    const auto level = extensionLevel(priority);

    for (Loaded* loaded: *active)
    {
        if (!loaded->m_started)
        {
            continue;
        }
        {
            const std::scoped_lock lock(loaded->m_logLock);
            if (!loaded->m_logWanted || level < loaded->m_logMinLevel)
            {
                continue;
            }
            if (loaded->m_logStopping || loaded->m_logQueue.size() >= MaxQueuedLogRecords)
            {
                loaded->m_logsDropped.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            QueuedLogRecord record;
            record.m_timestampUs = nowMicroseconds();
            record.m_level = level;
            record.m_subject = to_string(subject);
            record.m_message = std::string(message);
            loaded->m_logQueue.push_back(std::move(record));
        }
        loaded->m_logCondition.notify_one();
    }
}

xmq_status ExtensionHost::hostPublishLocal(void* context, const xmq_str topic, const xmq_str payload)
{
    const auto* loaded = static_cast<Loaded*>(context);
    if (!loaded || !loaded->m_table || !(loaded->m_table->capabilities & XMQ_CAP_SOURCE) ||
        !loaded->m_host->m_localPublisher)
        return XMQ_NOT_SUPPORTED;
    if (!topic.data || topic.length == 0 || topic.length > 65535 ||
        (!payload.data && payload.length != 0) || payload.length > 16 * 1024 * 1024)
        return XMQ_ERROR;
    const auto name = std::string_view(topic.data, topic.length);
    if (name.starts_with('$') || name.find_first_of("+#") != name.npos ||
        std::ranges::any_of(name, [](unsigned char c) { return c < 0x20 || c == 0x7f; }))
        return XMQ_ERROR;
    try
    {
        return loaded->m_host->m_localPublisher(loaded->label(), name,
            payload.length ? std::string_view(payload.data, payload.length) : std::string_view("")) ? XMQ_OK : XMQ_ERROR;
    }
    catch (...)
    {
        return XMQ_ERROR;
    }
}

void ExtensionHost::hostReportExport(void* context, uint32_t outcome, xmq_str path, xmq_str keyword) noexcept
{
    auto* loaded = static_cast<Loaded*>(context);
    if (!loaded || outcome >= XMQ_EXPORT_OUTCOME_COUNT)
        return;

    try
    {
        const std::scoped_lock lock(loaded->m_exportLock);
        ++loaded->m_exportOutcomes[outcome];
        if (outcome == XMQ_EXPORT_SCHEMA_REJECTED)
        {
            loaded->m_lastSchemaPath = path.data ? std::string(path.data, path.length) : std::string{};
            loaded->m_lastSchemaKeyword = keyword.data ? std::string(keyword.data, keyword.length) : std::string{};
        }
    }
    catch (...)
    {
        // Diagnostics must never interrupt an extension worker.
    }
}

void ExtensionHost::hostInvalidateAcl(void* context)
{
    auto* loaded = static_cast<Loaded*>(context);
    if (loaded != nullptr && loaded->m_host != nullptr)
    {
        loaded->m_host->invalidateAcl();
    }
}

unique_ptr<ExtensionHost::Loaded> ExtensionHost::load(const Configured& configured, std::string* reason)
{
    auto loaded = make_unique<Loaded>();
    const auto fail = [&](const std::string& message)
    {
        if (reason)
            *reason = message;
        m_logger.error(configured.m_name + ": " + message);
        if (loaded->m_handle)
            closeLibrary(loaded->m_handle);
        return unique_ptr<Loaded>{};
    };
    loaded->m_name = configured.m_name;
    loaded->m_extensionInstance = configured.m_extensionInstance;
    loaded->m_group = configured.m_group;
    loaded->m_displayName = configured.m_displayName;
    loaded->m_fromDatabase = configured.m_fromDatabase;
    loaded->m_library = configured.m_library;
    loaded->m_settings = configured.m_settings;
    loaded->m_required = configured.m_required;
    loaded->m_source = configured.m_source;
    loaded->m_host = this;

    loaded->m_handle = openLibrary(configured.m_library);
    if (loaded->m_handle == nullptr)
    {
        return fail(format("cannot load {}: {}", configured.m_library.string(), libraryError()));
    }

    auto* describe = reinterpret_cast<xmq_extension_describe_fn>(
        findSymbol(loaded->m_handle, XMQ_EXTENSION_DESCRIBE_SYMBOL));
    if (describe == nullptr)
    {
        return fail(format("{} exports no {}, so it is not an XMQ extension.",
                           configured.m_library.string(),
                              XMQ_EXTENSION_DESCRIBE_SYMBOL));
    }

    loaded->m_table = describe(XMQ_EXTENSION_ABI_MAJOR, XMQ_EXTENSION_ABI_MINOR);
    if (loaded->m_table == nullptr)
    {
        return fail(format("declined ABI {}.{}, so it was built for another broker.",
                            XMQ_EXTENSION_ABI_MAJOR, XMQ_EXTENSION_ABI_MINOR));
    }

    // ABI 1.4 appends native identity authentication, 1.5 appends setting presets. Accept the
    // previous tables unchanged; the appended fields are read only after a size check. Reject
    // unknown intermediate layouts.
    if (loaded->m_table->struct_size != sizeof(xmq_extension) &&
        loaded->m_table->struct_size != offsetof(xmq_extension, presets) &&
        loaded->m_table->struct_size != offsetof(xmq_extension, authenticate_identity) &&
        loaded->m_table->struct_size != offsetof(xmq_extension, page) &&
        loaded->m_table->struct_size != offsetof(xmq_extension, enhanced_authenticator) &&
        loaded->m_table->struct_size != offsetof(xmq_extension, recheck_authenticator))
    {
        return fail(format("describes itself with {} bytes where this broker knows {} - rebuild "
                              "it against this broker's xmq_extension.h.",
                              loaded->m_table->struct_size, sizeof(xmq_extension)));
    }

    if (loaded->m_table->create == nullptr || loaded->m_table->destroy == nullptr)
    {
        return fail("has no create/destroy pair.");
    }

    const string declared = loaded->m_table->name == nullptr ? string{} : loaded->m_table->name;
    if (declared != configured.m_name)
    {
        // Loading it anyway would mean the configuration names one extension and the broker runs
        // another, which is exactly the confusion a name is for. Both names and the file, because
        // the entry is usually right and the spelling wrong - and say it was not loaded, or an
        // author reads one error line and still waits for the extension to answer.
        return fail(format("the library in {} calls itself '{}'. Make the two "
                              "names match, in {} or in the extension.",
                              configured.m_library.string(), declared,
                              configured.m_source.string()));
    }

    loaded->m_hostTable = {.struct_size = sizeof(xmq_host),
                           .context = loaded.get(),
                           .log = &ExtensionHost::hostLog,
                           .setting = &ExtensionHost::hostSetting,
                           .broker_version = &ExtensionHost::hostBrokerVersion,
                           .user_database_uri = &ExtensionHost::hostUserDatabaseUri,
                           .invalidate_acl = &ExtensionHost::hostInvalidateAcl,
                           .want_event_attributes = &ExtensionHost::hostWantEventAttributes,
                           .event_attribute = &ExtensionHost::hostEventAttribute,
                           .tap_messages = &ExtensionHost::hostTapMessages,
                           .request_logs = &ExtensionHost::hostRequestLogs,
                           .publish_local = m_localPublisher ? &ExtensionHost::hostPublishLocal : nullptr,
                           .report_export = &ExtensionHost::hostReportExport};

    loaded->m_instance = loaded->m_table->create(&loaded->m_hostTable);
    if (loaded->m_instance == nullptr)
    {
        const auto detail = takeLastError(*loaded);
        return fail(detail.empty() ? "failed to create an instance." : detail);
    }

    return loaded;
}

filesystem::path ExtensionHost::configurationPathFor(const filesystem::path& configurationPath)
{
    if (configurationPath.empty())
    {
        return {};
    }
    return filesystem::path(configurationPath).replace_filename("xmq_extensions.conf");
}

filesystem::path ExtensionHost::configurationDirectoryFor(const filesystem::path& configurationPath)
{
    if (configurationPath.empty())
    {
        return {};
    }
    return filesystem::path(configurationPath).replace_filename("xmq_extensions.d");
}

void ExtensionHost::createConfigurationFragments(const filesystem::path& configurationPath,
                                                 LogEngine&              logEngine)
{
    const auto directory = configurationDirectoryFor(configurationPath);
    error_code errorCode;
    if (directory.empty() || !filesystem::is_directory(directory, errorCode))
    {
        return;
    }

    const Logger logger(logEngine, "[extensions] ");
    for (const auto& entry: filesystem::directory_iterator(directory, errorCode))
    {
        if (!entry.is_regular_file(errorCode) || entry.path().extension() != ".template")
        {
            continue;
        }

        auto fragment = entry.path();
        fragment.replace_extension(); // <name>.conf.template -> <name>.conf
        if (fragment.extension() != ".conf" || filesystem::exists(fragment, errorCode))
        {
            continue;
        }

        filesystem::copy_file(entry.path(), fragment, errorCode);
        if (errorCode)
        {
            // Reported and stepped over, never fatal: the extension it would have configured is
            // simply not configured, and a broker that refuses to start over a file it could not
            // write is worse than a broker running with one extension fewer.
            logger.error(format("{}: {}, so the extension it configures is not loaded.",
                                fragment.string(), errorCode.message()));
            continue;
        }

        // The same permissions the installed templates have: a fragment can hold a password.
        filesystem::permissions(fragment,
                                filesystem::perms::owner_read | filesystem::perms::owner_write |
                                filesystem::perms::group_read,
                                errorCode);
        logger.info(format("{} was not found, so a starting one was created (copied from {}).",
                           fragment.string(), entry.path().string()));
    }
}

void ExtensionHost::readConfigurationFile(const filesystem::path&        path, const Logger& logger,
                                          vector<Configured>&            extensions,
                                          map<string, filesystem::path>& seenIn)
{
    try
    {
        Buffer content;
        content.loadFromFile(path);

        xdoc::Document document;
        document.load(content);

        for (const auto& node: document.root()->nodes("extensions"))
        {
            Configured configured;
            configured.m_name = node->getString("name").trim().c_str();
            configured.m_extensionInstance = node->getString("extension_instance").trim().c_str();
            configured.m_group = node->getString("group").trim().c_str();
            configured.m_library = node->getString("library").trim().c_str();

            // Recorded rather than skipped. It used to be dropped here, which made a switched-off
            // extension invisible to the broker - and so absent from a screen that promises to list
            // every one of them, switched off included.
            if (const auto enabled = node->findFirst("enabled", xdoc::SearchMode::Recursive))
            {
                configured.m_enabled = enabled->getBoolean();
            }
            if (configured.m_name.empty() || configured.m_library.empty())
            {
                logger.error(path.string() + ": an entry has no name or no library, skipping it.");
                continue;
            }

            // Read after 'enabled', so switching an extension off is enough on its own: an entry
            // that is both required and disabled is a contradiction the operator has already
            // resolved by disabling it.
            if (const auto required = node->findFirst("required", xdoc::SearchMode::Recursive))
            {
                configured.m_required = required->getBoolean();
            }

            // "_comment" keys are how this file is documented to whoever opens it, and they are
            // not settings. Dropped rather than handed to the extension, which would otherwise see
            // a setting it never defined.
            configured.m_settings.erase("_comment");

            if (const auto settings = node->findFirst("settings", xdoc::SearchMode::Recursive))
            {
                for (const auto& setting: settings->nodes())
                {
                    configured.m_settings[std::string(setting->getName())] = setting->getString().c_str();
                }
            }
            // Two entries of one name are now a normal thing: they are two settings sets of the
            // same extension, each with its own filters, sink and queue. What is still a mistake is
            // two entries with the same name *and* the same instance - an entry repeated in
            // xmq_extensions.conf and in a shipped fragment, for example. The first one wins.
            const auto identity = configured.identity();
            if (const auto seen = seenIn.find(identity);
                seen != seenIn.end())
            {
                logger.error(format("{}: '{}' is already configured in {}, ignoring this one.",
                                    path.string(), identity, seen->second.string()));
                continue;
            }
            seenIn.emplace(identity, path);

            configured.m_source = path;
            extensions.push_back(std::move(configured));
        }
    }
    catch (const Exception& e)
    {
        // Reported and ignored: a broker that will not start because an extension list is malformed
        // is a broker held hostage by an optional feature. One bad file also costs only itself -
        // the others in the directory are still read.
        logger.error(format("{}: {}, ignored.", path.string(), e.what()));
    }
}

vector<ExtensionHost::Configured> ExtensionHost::readConfiguration(const filesystem::path& configurationPath,
                                                                   LogEngine&              logEngine)
{
    vector<Configured> extensions;
    const Logger       logger(logEngine, "[extensions] ");
    error_code         errorCode;

    /// Which file each name came from, so a repeat can say what it collided with.
    map<string, filesystem::path> seenIn;

    // The single file first, then the directory. Both, because an installation with one extension
    // is easier to read as one file, and an installation whose extensions each install their own
    // fragment cannot be made to share one - two packages editing one JSON file is exactly the
    // merge nobody wants to do by hand.
    if (const auto path = configurationPathFor(configurationPath);
        !path.empty() && filesystem::exists(path, errorCode))
    {
        readConfigurationFile(path, logger, extensions, seenIn);
    }

    // Before the directory is read, not after: a fragment created here is one of the fragments
    // this call is meant to find.
    createConfigurationFragments(configurationPath, logEngine);

    const auto directory = configurationDirectoryFor(configurationPath);
    if (directory.empty() || !filesystem::is_directory(directory, errorCode))
    {
        return extensions;
    }

    // Sorted by name, because the order extensions are asked in is part of what they mean: the
    // broker stops at the first authenticator that answers. Directory iteration order is whatever
    // the filesystem feels like, which would make that order differ between two machines holding
    // the same files. Hence the convention of a numeric prefix - 10-, 20- - in the name.
    vector<filesystem::path> fragments;
    for (const auto& entry: filesystem::directory_iterator(directory, errorCode))
    {
        if (entry.is_regular_file(errorCode) && entry.path().extension() == ".conf")
        {
            fragments.push_back(entry.path());
        }
    }
    ranges::sort(fragments);

    for (const auto& fragment: fragments)
    {
        readConfigurationFile(fragment, logger, extensions, seenIn);
    }

    return extensions;
}

vector<ExtensionHost::Configured> ExtensionHost::discoverInstalled(vector<Configured> configured)
{
    // Siblings of the configured libraries: an installation puts all of them in one directory, and
    // the configuration names that directory through the entries it already has.
    vector<filesystem::path> directories;
    vector<filesystem::path> known;
    for (const auto& entry: configured)
    {
        error_code errorCode;
        known.push_back(filesystem::weakly_canonical(entry.m_library, errorCode));
        const auto parent = entry.m_library.parent_path();
        if (parent.empty() || ranges::find(directories, parent) != directories.end())
        {
            continue;
        }
        directories.push_back(parent);
    }

    // Names the configuration already accounts for, in either state.
    const auto named = [this, &configured](const string& name)
    {
        const auto matches = [&name](const auto& candidate) { return candidate.m_name == name; };
        return ranges::any_of(configured, matches) ||
               ranges::any_of(m_configuredOnly, matches) ||
               ranges::any_of(m_loaded, [&name](const auto& candidate) { return candidate->m_name == name; });
    };

    for (const auto& directory: directories)
    {
        error_code errorCode;
        if (!filesystem::is_directory(directory, errorCode))
        {
            continue;
        }
        for (const auto& entry: filesystem::directory_iterator(directory, errorCode))
        {
            if (errorCode || !entry.is_regular_file(errorCode))
            {
                continue;
            }
            const auto fileName = entry.path().filename().string();
            const auto extension = entry.path().extension().string();
            if (!fileName.starts_with("libxmq_") ||
                (extension != ".so" && extension != ".dylib" && extension != ".dll"))
            {
                continue;
            }
            const auto canonical = filesystem::weakly_canonical(entry.path(), errorCode);
            if (ranges::find(known, canonical) != known.end())
            {
                continue;
            }

            // Read what the library says about itself, then let it go: discovery must not start it,
            // and must not leave a second copy of its code open for the life of the broker.
            void* handle = openLibrary(entry.path());
            if (handle == nullptr)
            {
                m_logger.debug([&entry] { return entry.path().string() + ": not a loadable extension, skipped."; });
                continue;
            }
            const auto describe = reinterpret_cast<xmq_extension_describe_fn>(
                findSymbol(handle, XMQ_EXTENSION_DESCRIBE_SYMBOL));
            const xmq_extension* description = describe == nullptr ? nullptr
                                                                  : describe(XMQ_EXTENSION_ABI_MAJOR,
                                                                             XMQ_EXTENSION_ABI_MINOR);
            if (description == nullptr || description->name == nullptr)
            {
                closeLibrary(handle);
                continue;
            }

            Configured candidate;
            candidate.m_name = description->name;
            candidate.m_library = entry.path();
            candidate.m_enabled = false;
            candidate.m_required = false;
            const string version = description->version == nullptr ? string{} : description->version;
            const string summary = description->description == nullptr ? string{} : description->description;
            const auto capabilities = description->capabilities;

            if (named(candidate.m_name))
            {
                closeLibrary(handle);
                continue;
            }

            // The accounts database is not one of the switches this page offers: an installation
            // either configures it (the template does) or does not run with accounts at all.
            // Starting it from discovery would turn a deliberately bare broker into one with a
            // store it never asked for, so it is simply not listed as an available extra.
            if (candidate.m_name == "user-database")
            {
                closeLibrary(handle);
                continue;
            }

            Discovered discovered;
            discovered.m_configured = candidate;
            discovered.m_description.m_name = candidate.m_name;
            discovered.m_description.m_version = version;
            discovered.m_description.m_description = summary;
            discovered.m_description.m_library = candidate.m_library;
            discovered.m_description.m_running = false;
            discovered.m_description.m_capabilities = capabilities;
            if (description->settings != nullptr)
            {
                for (size_t at = 0; at < description->setting_count; ++at)
                {
                    const auto& declared = description->settings[at];
                    if (declared.name == nullptr)
                    {
                        continue;
                    }
                    discovered.m_description.m_settings.push_back(
                        {.m_name = declared.name,
                         .m_label = declared.label == nullptr ? string{} : declared.label,
                         .m_description = declared.description == nullptr ? string{} : declared.description,
                         .m_type = static_cast<xmq_setting_type>(declared.type),
                         .m_defaultValue = declared.default_value == nullptr ? string{} : declared.default_value,
                         .m_choices = declared.choices == nullptr ? string{} : declared.choices,
                         .m_required = declared.required != 0,
                         .m_value = declared.default_value == nullptr ? string{} : declared.default_value,
                         .m_declared = true});
                }
            }
            describePresets(*description, discovered.m_description.m_presets);
            closeLibrary(handle);

            m_logger.debug([&candidate]
            {
                return candidate.m_name + " is installed but not configured; listed as stopped.";
            });
            m_discovered.push_back(std::move(discovered));
        }
    }

    return configured;
}

ExtensionHost::Report ExtensionHost::reloadSettings(const vector<Configured>& extensions, const string_view only)
{
    Report report;

    for (const auto& configured: extensions)
    {
        if (!configured.m_enabled || (!only.empty() && configured.identity() != only))
            continue;
        const auto loaded = ranges::find_if(m_loaded, [&configured](const auto& candidate)
        {
            return candidate->identity() == configured.identity();
        });
        if (loaded == m_loaded.end() || !(*loaded)->m_started)
        {
            // Not loaded, so there is nothing here to reconfigure. Loading it is the other half of
            // this and is not done here - see the note on the declaration.
            continue;
        }

        // Kept, because the new ones are put in place before the extension is asked and have to
        // come back out if it says no. An extension that refused a change and is then described
        // with the refused values tells the operator it accepted them - which is what happened
        // here until it was found from the screen: navigate away, come back, and a rejected
        // database URI was still sitting in the field as though it had taken.
        std::map<std::string, std::string> previous;
        {
            const std::scoped_lock lock((*loaded)->m_settingsLock);
            if ((*loaded)->m_settings == configured.m_settings)
            {
                continue; // unchanged: an extension that has not changed is not disturbed at all
            }
            previous = (*loaded)->m_settings;
            (*loaded)->m_settings = configured.m_settings;
        }

        // Told after the settings are in place, never before: the callback's whole job is to read
        // them, and an extension that read the old ones would apply the change it was told about
        // by not applying it.
        if ((*loaded)->m_table->reload == nullptr)
        {
            report.m_notes.push_back(configured.identity() +
                                     ": settings changed, but it does not take them while running - "
                                     "restart the broker to apply them.");
            continue;
        }

        takeLastError(**loaded); // anything older than this call must not be read as its reason
        if ((*loaded)->m_table->reload((*loaded)->m_instance) != XMQ_OK)
        {
            const auto reason = takeLastError(**loaded);
            {
                const std::scoped_lock lock((*loaded)->m_settingsLock);
                (*loaded)->m_settings = previous;
            }
            // The file too, or the refused values come back at the next start - and the entry a
            // restart would read is not what the running broker is using. The values put back are
            // the ones held in memory, so a secret goes back whole rather than as its mask.
            // The verdict on its own line, the extension's own account of it below: the two
            // answer different questions, and one paragraph makes the reader find the seam.
            report.m_problems.push_back(
                configured.identity() + ": refused the new settings and keeps what it had." +
                (reason.empty() ? string{} : "\n\n" + reason));
            report += writeSettings(configured.identity(), previous);
            continue;
        }
        report.m_notes.push_back(configured.identity() + ": settings applied.");
    }

    if (!only.empty())
        return report;

    // Start entries that request it and are not already running.
    for (const auto& configured: extensions)
    {
        if (!configured.m_enabled)
            continue;
        const auto known = ranges::find_if(m_loaded, [&configured](const auto& candidate)
        {
            return candidate->identity() == configured.identity();
        });
        if (known == m_loaded.end() || !(*known)->m_started)
        {
            report += enable(configured);
        }
    }

    // Switched off: loaded and running, but the configuration no longer asks for it - either the
    // entry is gone or it now says enabled: false, and both mean the same thing here.
    vector<string> departed;
    for (const auto& loaded: m_loaded)
    {
        if (!loaded->m_started)
        {
            continue;
        }
        if (ranges::none_of(extensions, [&loaded](const auto& configured)
        {
            return configured.m_enabled && configured.identity() == loaded->identity();
        }))
        {
            departed.push_back(loaded->identity());
        }
    }
    for (const auto& name: departed)
    {
        report += disable(name);
    }

    for (const auto& line: report.m_notes)
    {
        m_logger.info(line);
    }
    for (const auto& line: report.m_problems)
    {
        m_logger.error(line);
    }
    return report;
}

namespace {

/// The items of a JSON array of strings, or false when the value is not one.
///
/// A bare value is a one-item list: a list setting written by hand may hold a single item as a
/// plain string, which is what the configuration looks like before the interface has touched it.
bool parseStringList(const std::string& text, std::vector<std::string>& items)
{
    items.clear();
    size_t at = 0;
    const auto skipSpace = [&text, &at]
    {
        while (at < text.size() && std::isspace(static_cast<unsigned char>(text[at])) != 0)
        {
            ++at;
        }
    };

    skipSpace();
    if (at == text.size())
    {
        return true;
    }
    if (text[at] != '[')
    {
        items.push_back(text);
        return true;
    }

    ++at;
    skipSpace();
    if (at < text.size() && text[at] == ']')
    {
        ++at;
        skipSpace();
        return at == text.size();
    }

    while (true)
    {
        skipSpace();
        if (at >= text.size() || text[at] != '"')
        {
            return false;
        }
        ++at;
        std::string item;
        while (at < text.size() && text[at] != '"')
        {
            if (text[at] != '\\')
            {
                item += text[at++];
                continue;
            }
            if (++at >= text.size())
            {
                return false;
            }
            switch (text[at])
            {
                case '"': item += '"'; break;
                case '\\': item += '\\'; break;
                case '/': item += '/'; break;
                case 'b': item += '\b'; break;
                case 'f': item += '\f'; break;
                case 'n': item += '\n'; break;
                case 'r': item += '\r'; break;
                case 't': item += '\t'; break;
                default: return false;
            }
            ++at;
        }
        if (at >= text.size())
        {
            return false;
        }
        ++at;
        items.push_back(std::move(item));
        skipSpace();
        if (at < text.size() && text[at] == ',')
        {
            ++at;
            continue;
        }
        if (at < text.size() && text[at] == ']')
        {
            ++at;
            skipSpace();
            return at == text.size();
        }
        return false;
    }
}

} // namespace

void ExtensionHost::appendDataIntegrations(vector<Configured>& extensions) const
{
    if (!m_dataIntegrationStore)
    {
        return;
    }
    for (const auto& row: m_dataIntegrationStore->list())
    {
        const auto existing = ranges::find_if(extensions, [&](const auto& candidate)
        {
            return candidate.m_name == row.m_extension && candidate.m_extensionInstance.empty();
        });
        if (existing == extensions.end())
        {
            m_logger.error(format("data integration '{}': extension {} is not configured.",
                                  row.m_name, row.m_extension));
            continue;
        }
        Configured configured;
        configured.m_name = row.m_extension;
        configured.m_extensionInstance = row.m_extensionInstance;
        configured.m_displayName = row.m_name;
        configured.m_fromDatabase = true;
        configured.m_enabled = row.m_enabled;
        configured.m_library = existing->m_library;
        configured.m_settings = row.m_settings;
        extensions.push_back(std::move(configured));
    }
}

vector<ExtensionHost::Configured> ExtensionHost::configured(const filesystem::path& brokerConfiguration) const
{
    auto extensions = readConfiguration(brokerConfiguration, *m_logEngine);
    appendDataIntegrations(extensions);
    return extensions;
}

void ExtensionHost::start(const vector<Configured>& extensions, const filesystem::path& configurationPath)
{
    m_configurationPath = configurationPath;

    // Everything the configuration names, and everything installed beside it that it does not.
    // The latter is listed on the Extensions page as stopped rather than being invisible.
    auto toStart = discoverInstalled(extensions);
    appendDataIntegrations(toStart);

    if (toStart.empty())
    {
        return;
    }

    // Named rather than counted, because the operator has to know which one to repair, and a
    // broker that says "an extension is missing" has told them nothing they can act on.
    Strings missingRequired;

    for (const auto& configured: toStart)
    {
        if (!configured.m_enabled)
        {
            // Its library is never opened. Remembered, so the screen can show it and switch it on.
            m_configuredOnly.push_back(configured);
            continue;
        }

        auto loaded = load(configured);
        if (!loaded)
        {
            // load() has said why. A broken optional extension does not stop the broker; a broken
            // required one does, and the two are told apart here rather than in load().
            if (configured.m_required)
            {
                missingRequired.push_back(configured.identity());
            }
            continue;
        }

        // A configuration that lacks a required setting is loaded and kept available, but not
        // started: an authorizer without an endpoint has nothing to answer yet. Applying the
        // setting later starts it; a restart with the same gap must not look like a broken library.
        const auto missing = missingRequiredSettings(loaded->m_table, configured.m_settings);
        if (!missing.empty())
        {
            m_logger.info(format("{} {} loaded; no configuration starts until {}.", loaded->label(), loaded->m_table->version == nullptr ? "" : loaded->m_table->version, joinNames(missing)));
            m_loaded.push_back(std::move(loaded));
            continue;
        }

        if (loaded->m_table->start != nullptr && loaded->m_table->start(loaded->m_instance) != XMQ_OK)
        {
            m_logger.error(loaded->label() + ": failed to start, unloading it.");
            unload(*loaded);
            if (configured.m_required)
            {
                missingRequired.push_back(configured.identity());
            }
            continue;
        }
        loaded->m_started = true;

        m_logger.info(format("{} {} loaded from {}.", loaded->label(),
                             loaded->m_table->version == nullptr ? "" : loaded->m_table->version,
                             loaded->m_library.string()));

        m_loaded.push_back(std::move(loaded));
    }

    // One place decides what is on and which capabilities are live, so that starting up and
    // switching one off later cannot end up disagreeing about either.
    {
        const std::scoped_lock lock(m_loadedLock);
        publishActiveUnlocked();
    }

    // Before any thread is started: a broker that will not serve has no use for an event thread or
    // an authentication pool, and the destructor has less to unwind. Everything loaded so far is
    // stopped and unloaded by ~ExtensionHost when this leaves the Server constructor.
    if (!missingRequired.empty())
    {
        throw Exception("required extension" + String(missingRequired.size() > 1 ? "s " : " ") +
                        missingRequired.join(", ") +
                        " did not start; the broker will not serve MQTT until it does");
    }

    startWorkerThreads();
}

void ExtensionHost::startWorkerThreads()
{
    // Guarded by what is already running rather than by a flag: switching a second observer on must
    // not start a second delivery thread, and an extension switched on long after start-up must get
    // one if start-up had no reason to.
    if (m_watching.load(std::memory_order_relaxed) && !m_deliveryThread.joinable())
    {
        m_deliveryThread = thread(&ExtensionHost::deliveryThread, this);
    }

    // The same pool serves resolveGroup(), which is also allowed to block and also happens once
    // per connection - so an extension that only authorizes still needs it.
    if ((m_authenticating.load(std::memory_order_relaxed) ||
         m_enhancedAuthenticating.load(std::memory_order_relaxed) ||
         m_authorizing.load(std::memory_order_relaxed)) &&
        m_authenticationThreads.empty())
    {
        // Sized to the machine, because the work is now on every connection: a database round trip
        // and a costed KDF. Four was the figure from when an authenticator was an unusual thing to
        // have, and it put a ceiling of some thousands of connections a second on the whole broker.
        const auto cores = std::thread::hardware_concurrency();
        const auto threads = std::clamp<size_t>(cores == 0 ? MinAuthenticationThreads : cores,
                                                MinAuthenticationThreads, MaxAuthenticationThreads);
        for (size_t i = 0; i < threads; ++i)
        {
            m_authenticationThreads.emplace_back(&ExtensionHost::authenticationThread, this);
        }
        m_maxQueuedAuthentications.store(std::min(threads * QueuedAuthenticationsPerThread,
                                                  MaxQueuedAuthentications),
                                         std::memory_order_relaxed);
    }
}

void ExtensionHost::stop()
{
    if (m_terminated.exchange(true))
    {
        return;
    }

    m_watching.store(false, std::memory_order_relaxed);
    m_authenticating.store(false, std::memory_order_relaxed);
    m_authorizing.store(false, std::memory_order_relaxed);
    m_events.wakeup();
    if (m_deliveryThread.joinable())
    {
        m_deliveryThread.join();
    }

    for (size_t i = 0; i < m_authenticationThreads.size(); ++i)
    {
        m_authentications.wakeup();
    }
    for (auto& thread: m_authenticationThreads)
    {
        if (thread.joinable())
        {
            // An authenticator that never returns holds its thread here. Nothing can be done about
            // that from this side - there is no way to cancel a call already inside somebody
            // else's library - which is why the pool is small and why the log says who it is.
            thread.join();
        }
    }
    m_authenticationThreads.clear();

    // Anything still queued is owed an answer, and a broker that is stopping cannot give a real
    // one. Refusing is the honest reply and matches what a caller does with Unavailable.
    PendingAuth pending;
    while (m_authentications.pop_front(pending, chrono::milliseconds(0)))
    {
        m_queuedAuthentications.fetch_sub(1, std::memory_order_relaxed);
        if (pending.m_answer)
        {
            pending.m_answer(AuthDecision::Unavailable, nullptr, std::string{});
        }
    }

    PendingEnhancedAuth pendingEnhanced;
    while (m_enhancements.pop_front(pendingEnhanced, chrono::milliseconds(0)))
    {
        if (pendingEnhanced.m_answer)
        {
            pendingEnhanced.m_answer(EnhancedDecision::Unavailable, {}, nullptr);
        }
    }

    PendingRecheck pendingRecheck;
    while (m_rechecks.pop_front(pendingRecheck, chrono::milliseconds(0)))
    {
        if (pendingRecheck.m_answer)
        {
            pendingRecheck.m_answer(AuthDecision::Unavailable, std::string{});
        }
    }

    if (const auto refused = m_refusedAuthentications.load(std::memory_order_relaxed); refused > 0)
    {
        m_logger.warning(format("{} connections were refused because no authentication thread was free.",
                                refused));
    }

    if (const auto dropped = m_dropped.load(std::memory_order_relaxed); dropped > 0)
    {
        m_logger.warning(format("{} events were dropped: an observer could not keep up.", dropped));
    }

    // Emptied first: the threads above have been joined by now, but the snapshot is what any
    // straggler would iterate, and it must not name records that are about to be destroyed.
    m_active.store(nullptr, std::memory_order_release);

    // Reverse order, so an extension that was loaded first is destroyed last - the same courtesy
    // the loader gives its own libraries.
    for (auto& extension: std::views::reverse(m_loaded))
    {
        unload(*extension);
    }
    m_loaded.clear();
}

void ExtensionHost::publishActiveUnlocked()
{
    auto active = std::make_unique<ActiveList>();
    auto watching = false;
    auto authenticating = false;
    auto authorizing = false;
    auto tapping = false;
    auto logTapping = false;
    auto enhancedAuthenticating = false;

    for (const auto& loaded: m_loaded)
    {
        if (!loaded->m_started)
        {
            continue;
        }
        active->push_back(loaded.get());

        if (loaded->m_table->observer != nullptr && loaded->m_table->observer->on_event != nullptr)
        {
            watching = true;
        }
        if (authenticatorOfTable(*loaded->m_table) != nullptr)
        {
            authenticating = true;
        }
        if (enhancedAuthenticatorOfTable(*loaded->m_table) != nullptr)
        {
            enhancedAuthenticating = true;
        }
        if (authorizerOfTable(*loaded->m_table) != nullptr)
        {
            authorizing = true;
        }
        if (messageTapOf(*loaded->m_table) != nullptr)
        {
            tapping = true;
        }
        if (logTapOf(*loaded->m_table) != nullptr)
        {
            logTapping = true;
        }
    }

    // Recomputed rather than only ever set: switching the last authenticator off has to put the
    // CONNECT path back to the shape it had before any extension was loaded, or the broker keeps
    // paying for a capability nobody provides.
    m_watching.store(watching, std::memory_order_relaxed);
    m_authenticating.store(authenticating, std::memory_order_relaxed);
    m_enhancedAuthenticating.store(enhancedAuthenticating, std::memory_order_relaxed);
    m_authorizing.store(authorizing, std::memory_order_relaxed);
    m_tapping.store(tapping, std::memory_order_relaxed);
    m_logTapping.store(logTapping, std::memory_order_relaxed);

    // Named, not just implied: "the extension is loaded" and "the broker copies bodies for it"
    // are different facts, and only this one decides whether the publish path pays for a tap.
    m_logger.info(format("capabilities: observer={}, authenticator={}, authorizer={}, message tap={}, log tap={}.",
                         watching, authenticating, authorizing, tapping, logTapping));

    // Kept rather than swapped out: a reader may still be walking the previous one, and it holds a
    // bare pointer to it.
    m_snapshots.push_back(std::move(active));
    m_active.store(m_snapshots.back().get(), std::memory_order_release);
}

bool ExtensionHost::quiesce(Loaded& loaded, const Logger& logger)
{
    // Generous, because an authenticator is allowed to block on a directory server and a client is
    // waiting on that answer. Bounded, because a wait without an end is a broker that stops
    // answering its own interface.
    constexpr auto patience = chrono::seconds(30);
    constexpr auto step = chrono::milliseconds(20);

    const auto deadline = chrono::steady_clock::now() + patience;
    while (loaded.m_inFlight.load(std::memory_order_acquire) > 0)
    {
        if (chrono::steady_clock::now() >= deadline)
        {
            logger.error(loaded.m_name + ": " + to_string(loaded.m_inFlight.load()) +
                         " call(s) are still inside it after " + to_string(patience.count()) +
                         "s; leaving it running rather than pulling the ground from under them.");
            return false;
        }
        this_thread::sleep_for(step);
    }
    return true;
}

vector<ExtensionHost::Description> ExtensionHost::describe() const
{
    vector<Description> described;
    const auto          allConfigured = configured(m_configurationPath);
    const auto          enabledOf = [&allConfigured](const string& name, const string& extensionInstance,
                                                    bool fromDatabase)
    {
        const auto base = ranges::find_if(allConfigured, [&](const auto& candidate)
        {
            return candidate.m_name == name && candidate.m_extensionInstance.empty();
        });
        const auto self = ranges::find_if(allConfigured, [&](const auto& candidate)
        {
            return candidate.m_name == name && candidate.m_extensionInstance == extensionInstance;
        });
        // A database-backed row carries only the configuration's own flag; the extension's flag
        // lives in the file entry that loaded it.
        const bool extensionFlag = base != allConfigured.end() ? base->m_enabled : !fromDatabase;
        const bool configurationFlag = self != allConfigured.end() ? self->m_enabled : false;
        return pair {extensionFlag, configurationFlag};
    };

    const std::scoped_lock lock(m_loadedLock);
    for (const auto& loaded: m_loaded)
    {
        Description one;
        one.m_name = loaded->m_name;
        one.m_extensionInstance = loaded->m_extensionInstance;
        one.m_group = loaded->m_group;
        one.m_displayName = loaded->m_displayName;
        one.m_fromDatabase = loaded->m_fromDatabase;
        one.m_library = loaded->m_library;
        one.m_source = loaded->m_source;
        one.m_running = loaded->m_started;
        {
            const auto [extensionFlag, configurationFlag] =
                enabledOf(loaded->m_name, loaded->m_extensionInstance, loaded->m_fromDatabase);
            one.m_extensionEnabled = extensionFlag;
            one.m_configurationEnabled = configurationFlag;
        }
        one.m_required = loaded->m_required;
        one.m_eventsDelivered = loaded->m_eventsDelivered.load(std::memory_order_relaxed);
        one.m_admitted = loaded->m_admitted.load(std::memory_order_relaxed);
        one.m_refused = loaded->m_refused.load(std::memory_order_relaxed);
        one.m_storeErrors = loaded->m_storeErrors.load(std::memory_order_relaxed);
        one.m_messagesDelivered = loaded->m_messagesDelivered.load(std::memory_order_relaxed);
        one.m_messagesDropped = loaded->m_messagesDropped.load(std::memory_order_relaxed);
        one.m_logsDelivered = loaded->m_logsDelivered.load(std::memory_order_relaxed);
        one.m_logsDropped = loaded->m_logsDropped.load(std::memory_order_relaxed);
        {
            const std::scoped_lock lock(loaded->m_exportLock);
            one.m_exportOutcomes = loaded->m_exportOutcomes;
            one.m_lastSchemaPath = loaded->m_lastSchemaPath;
            one.m_lastSchemaKeyword = loaded->m_lastSchemaKeyword;
        }

        if (loaded->m_table != nullptr)
        {
            if (loaded->m_table->struct_size >= offsetof(xmq_extension, page) + sizeof(loaded->m_table->page))
            {
                one.m_page = loaded->m_table->page == nullptr ? "" : loaded->m_table->page;
            }
            one.m_version = loaded->m_table->version == nullptr ? "" : loaded->m_table->version;
            one.m_capabilities = loaded->m_table->capabilities;

            one.m_description = loaded->m_table->description == nullptr ? "" : loaded->m_table->description;
        }

        const std::scoped_lock settingsLock(loaded->m_settingsLock);
        auto                   remaining = loaded->m_settings;

        if (loaded->m_table != nullptr && loaded->m_table->settings != nullptr)
        {
            for (size_t at = 0; at < loaded->m_table->setting_count; ++at)
            {
                const auto& declared = loaded->m_table->settings[at];
                // A family is a pattern for other keys, not a key of its own: showing `group.*` as
                // a field would ask the operator to fill in a name that means nothing to the broker.
                if (declared.name == nullptr)
                {
                    continue;
                }
                auto setting = describedSetting(declared, declared.name, nullptr);
                // A family is sent as a template so the interface can offer "add a group" controls.
                // It has no value of its own and is never written as a key with a star in it.
                if (!isSettingFamily(declared.name))
                {
                    if (const auto held = remaining.find(setting.m_name); held != remaining.end())
                    {
                        setting.m_value = held->second;
                        remaining.erase(held);
                    }
                }
                one.m_settings.push_back(std::move(setting));
            }
        }
        describePresets(*loaded->m_table, one.m_presets);

        // A key in a declared family is declared too: the family says what its members mean. Only
        // what is left after that is a likely misspelling, which is the commonest reason a setting
        // quietly does nothing.
        for (const auto& [name, value]: remaining)
        {
            if (const auto* family = settingFamilyOf(loaded->m_table != nullptr ? loaded->m_table->settings : nullptr,
                                                     loaded->m_table != nullptr ? loaded->m_table->setting_count : 0,
                                                     name))
            {
                one.m_settings.push_back(describedSetting(*family, name, &value, true));
                continue;
            }
            one.m_settings.push_back({.m_name = name, .m_label = name, .m_value = value, .m_declared = false});
        }

        described.push_back(std::move(one));
    }

    // Read the descriptor of a disabled extension without creating or starting an instance.
    for (const auto& configured: m_configuredOnly)
    {
        Description one;
        one.m_name = configured.m_name;
        one.m_extensionInstance = configured.m_extensionInstance;
        one.m_group = configured.m_group;
        one.m_displayName = configured.m_displayName;
        one.m_fromDatabase = configured.m_fromDatabase;
        one.m_library = configured.m_library;
        one.m_source = configured.m_source;
        one.m_running = false;
        {
            const auto [extensionFlag, configurationFlag] =
                enabledOf(configured.m_name, configured.m_extensionInstance, configured.m_fromDatabase);
            one.m_extensionEnabled = extensionFlag;
            one.m_configurationEnabled = configurationFlag;
        }
        one.m_required = configured.m_required;

        auto remaining = configured.m_settings;
        const xmq_setting* declaredTable = nullptr;
        size_t             declaredCount = 0;
        if (auto* handle = openLibrary(configured.m_library))
        {
            const std::unique_ptr<void, decltype(&closeLibrary)> library(handle, &closeLibrary);
            const auto describe = reinterpret_cast<xmq_extension_describe_fn>(
                findSymbol(handle, XMQ_EXTENSION_DESCRIBE_SYMBOL));
            if (const auto* table = describe ? describe(XMQ_EXTENSION_ABI_MAJOR, XMQ_EXTENSION_ABI_MINOR) : nullptr)
            {
                one.m_version = table->version ? table->version : "";
                one.m_description = table->description ? table->description : "";
                one.m_capabilities = table->capabilities;
                declaredTable = table->settings;
                declaredCount = table->setting_count;
                for (size_t i = 0; table->settings && i < table->setting_count; ++i)
                {
                    const auto& field = table->settings[i];
                    if (field.name == nullptr)
                    {
                        continue;
                    }
                    auto setting = describedSetting(field, field.name, nullptr);
                    if (!isSettingFamily(field.name))
                    {
                        if (const auto held = remaining.find(field.name); held != remaining.end())
                        {
                            setting.m_value = held->second;
                            remaining.erase(held);
                        }
                    }
                    one.m_settings.push_back(std::move(setting));
                }
                describePresets(*table, one.m_presets);
            }
        }
        for (const auto& [name, value]: remaining)
        {
            if (const auto* family = settingFamilyOf(declaredTable, declaredCount, name))
            {
                one.m_settings.push_back(describedSetting(*family, name, &value, true));
                continue;
            }
            // Without a declaration we cannot know whether a value is safe to expose.
            one.m_settings.push_back({.m_name = name, .m_label = name, .m_type = XMQ_SETTING_SECRET,
                                      .m_value = value, .m_declared = false});
        }
        described.push_back(std::move(one));
    }

    // Installed but never configured: shown so it can be switched on from the page instead of
    // staying invisible until somebody writes an entry by hand.
    for (const auto& discovered: m_discovered)
    {
        described.push_back(discovered.m_description);
    }
    // Presentation travels with the library, not with broker-specific code. Read at most 64 KiB;
    // the browser validates the versioned schema and falls back to the ABI-generated form.
    for (auto& one: described)
    {
        const filesystem::path uiFile(one.m_library.string() + ".ui.json");
        error_code error;
        if (!filesystem::exists(uiFile, error))
        {
            continue;
        }
        const auto size = filesystem::file_size(uiFile, error);
        if (error || size > 65536)
        {
            one.m_uiError = "The extension UI description is unreadable or exceeds 64 KiB.";
            continue;
        }
        ifstream input(uiFile, ios::binary);
        string text(65537, '\0');
        input.read(text.data(), static_cast<streamsize>(text.size()));
        text.resize(static_cast<size_t>(input.gcount()));
        if (input.bad() || text.size() > 65536 || !input.eof())
        {
            one.m_uiError = "The extension UI description could not be read completely.";
            continue;
        }
        one.m_uiDefinition = std::move(text);
    }
    return described;
}

namespace {

/// Said in the log as well as returned. The answer reaches the screen, but a screen is free to
/// ignore it - and one did, which is how a refused write looked like a silent success.
ExtensionHost::Report refusedWrite(const Logger& logger, const string& name, const string& reason)
{
    const auto refusal = name + ": " + reason + ".";
    logger.error(refusal);
    return ExtensionHost::Report::problem(refusal);
}

} // namespace

ExtensionHost::Report ExtensionHost::writeEnabled(const string& name, const bool enabled)
{
    if (m_dataIntegrationStore)
    {
        const auto [extensionName, extensionInstance] = ExtensionHost::splitIdentity(name);
        const std::scoped_lock lock(m_loadedLock);
        const auto loaded = ranges::find_if(m_loaded, [&name](const auto& candidate)
        {
            return candidate->identity() == name;
        });
        const auto stopped = ranges::find_if(m_configuredOnly, [&name](const auto& candidate)
        {
            return candidate.identity() == name;
        });
        const bool fromDatabase = loaded != m_loaded.end() ? (*loaded)->m_fromDatabase
                                  : stopped != m_configuredOnly.end() && stopped->m_fromDatabase;
        if (fromDatabase)
        {
            try
            {
                m_dataIntegrationStore->setEnabled(extensionName, extensionInstance, enabled);
            }
            catch (const Exception& error)
            {
                return refusedWrite(m_logger, name, error.what());
            }
            return Report::note(name + (enabled ? ": enabled" : ": disabled"));
        }
    }

    filesystem::path source;
    {
        const std::scoped_lock lock(m_loadedLock);

        const auto loaded = ranges::find_if(m_loaded, [&name](const auto& candidate)
        {
            return candidate->identity() == name;
        });
        if (loaded != m_loaded.end())
        {
            source = (*loaded)->m_source;
        }
        else
        {
            const auto known = ranges::find_if(m_configuredOnly, [&name](const auto& candidate)
            {
                return candidate.identity() == name;
            });
            if (known == m_configuredOnly.end())
            {
                // Installed but never configured: enabling it writes a fragment of its own, which
                // becomes its configuration source from then on.
                const auto [extensionName, extensionInstance] = ExtensionHost::splitIdentity(name);
                const auto discovered = ranges::find_if(m_discovered, [&extensionName](const auto& candidate)
                {
                    return candidate.m_configured.m_name == extensionName;
                });
                if (discovered == m_discovered.end())
                {
                    return refusedWrite(m_logger, name, "no such extension");
                }
                if (!enabled)
                {
                    return Report::note(name + ": is not configured, so there is nothing to disable.");
                }
                if (!discovered->m_configured.m_source.empty())
                {
                    source = discovered->m_configured.m_source;
                    m_configuredOnly.push_back(discovered->m_configured);
                    m_discovered.erase(discovered);
                }
                else
                {
                const auto directory = configurationDirectoryFor(m_configurationPath);
                error_code errorCode;
                if (directory.empty())
                {
                    return refusedWrite(m_logger, name,
                                        "it is installed but not configured, and the broker's "
                                        "configuration path is unknown");
                }
                filesystem::create_directories(directory, errorCode);
                if (!filesystem::is_directory(directory, errorCode))
                {
                    return refusedWrite(m_logger, name,
                                        "it is installed but not configured, and " +
                                            directory.string() + " cannot be created");
                }
                const auto fragment = directory / ("90-" + fragmentStem(name) + ".conf");
                std::ofstream out(fragment);
                out << "{\n  \"extensions\": [{\n"
                    << "    \"name\": \"" << extensionName << "\",\n";
                if (!extensionInstance.empty())
                {
                    out << "    \"extension_instance\": \"" << extensionInstance << "\",\n";
                }
                out << "    \"library\": \"" << discovered->m_configured.m_library.string() << "\",\n"
                    << "    \"enabled\": true,\n"
                    << "    \"required\": false\n"
                    << "  }]\n}\n";
                out.close();
                if (!out)
                {
                    return refusedWrite(m_logger, name, "could not write " + fragment.string());
                }
                filesystem::permissions(fragment,
                                        filesystem::perms::owner_read | filesystem::perms::owner_write |
                                        filesystem::perms::group_read,
                                        errorCode);
                auto configured = discovered->m_configured;
                configured.m_extensionInstance = extensionInstance;
                configured.m_source = fragment;
                m_configuredOnly.push_back(std::move(configured));
                m_discovered.erase(discovered);
                const auto note = name + ": enabled in " + fragment.string() + ".";
                m_logger.info(note);
                return Report::note(note);
                }
            }
            else
                source = known->m_source;
        }
    }

    if (source.empty())
    {
        return refusedWrite(m_logger, name, "its configuration entry has no file to write back to");
    }

    try
    {
        Buffer content;
        content.loadFromFile(source);

        xdoc::Document document;
        document.load(content);

        auto found = false;
        for (const auto& node: document.root()->nodes("extensions"))
        {
            if (!nodeIsIdentity(node, name))
            {
                continue;
            }
            node->set("enabled", enabled);
            found = true;
            break;
        }

        if (!found)
        {
            return refusedWrite(m_logger, name, source.string() + " no longer holds an entry for it");
        }

        Buffer written;
        document.exportTo(xdoc::DataFormat::JSON, written, true);
        written.saveToFile(source);
    }
    catch (const Exception& e)
    {
        return refusedWrite(m_logger, name, "could not write " + source.string() + ": " + e.what());
    }

    const auto written = name + (enabled ? ": enabled in " : ": disabled in ") + source.string() + ".";
    m_logger.info(written);
    return Report::note(written);
}

ExtensionHost::Report ExtensionHost::writeSettings(const string& name, const map<string, string>& settings)
{
    filesystem::path    source;
    map<string, string> merged = settings;

    {
        const std::scoped_lock lock(m_loadedLock);

        const auto loaded = ranges::find_if(m_loaded, [&name](const auto& candidate)
        {
            return candidate->identity() == name;
        });
        if (loaded == m_loaded.end())
        {
            const auto [extensionName, extensionInstance] = ExtensionHost::splitIdentity(name);
            const auto stopped = ranges::find_if(m_configuredOnly, [&name](const auto& candidate)
            {
                return candidate.identity() == name;
            });
            const auto discovered = ranges::find_if(m_discovered, [&extensionName](const auto& item)
            {
                return item.m_configured.m_name == extensionName;
            });
            if (discovered == m_discovered.end() && stopped == m_configuredOnly.end())
                return refusedWrite(m_logger, name, "no such extension");
            if (discovered != m_discovered.end() && (discovered->m_description.m_capabilities & XMQ_CAP_SINK) != 0)
                return refusedWrite(m_logger, name, "configure the sink in its export extension");
            auto& configuration = stopped != m_configuredOnly.end() ? *stopped : discovered->m_configured;
            try
            {
                const auto directory = configurationDirectoryFor(m_configurationPath);
                const auto stem = fragmentStem(name);
                if (directory.empty() || stem.empty() || stem.find_first_not_of(
                    "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != string::npos)
                    return refusedWrite(m_logger, name, "cannot create a configuration fragment");
                filesystem::create_directories(directory);
                source = configuration.m_source.empty() ? directory / ("90-" + stem + ".conf") : configuration.m_source;
                xdoc::Document document;
                if (filesystem::exists(source))
                {
                    Buffer existing;
                    existing.loadFromFile(source);
                    document.load(existing);
                }
                else
                {
                    document.load(String(R"({"extensions":[{}]})"));
                }
                const auto entries = document.root()->nodes("extensions");
                const auto found = ranges::find_if(entries, [&name](const auto& node)
                {
                    return nodeIsIdentity(node, name);
                });
                if (filesystem::exists(source) && found == entries.end())
                    return refusedWrite(m_logger, name, "configuration fragment is already in use");
                const auto& entry = found != entries.end() ? *found : entries.front();
                entry->set("name", string(extensionName));
                if (extensionInstance.empty())
                {
                    entry->remove("extension_instance");
                }
                else
                {
                    entry->set("extension_instance", string(extensionInstance));
                }
                entry->set("library", configuration.m_library.string());
                entry->set("enabled", false);
                auto values = entry->findFirst("settings", xdoc::SearchMode::Recursive);
                if (!values)
                    values = entry->pushNode("settings");
                values->clear();
                for (auto& [key, value]: merged)
                {
                    if (value == secretMask)
                    {
                        const auto previous = configuration.m_settings.find(key);
                        if (previous != configuration.m_settings.end())
                            value = previous->second;
                    }
                    values->set(key, value);
                }
                Buffer written;
                document.exportTo(xdoc::DataFormat::JSON, written, true);
                if (!filesystem::exists(source))
                {
                    std::ofstream empty(source);
                    if (!empty)
                        return refusedWrite(m_logger, name, "cannot create configuration fragment");
                    filesystem::permissions(source, filesystem::perms::owner_read | filesystem::perms::owner_write);
                }
                written.saveToFile(source);
                configuration.m_source = source;
                configuration.m_extensionInstance = extensionInstance;
                configuration.m_settings = merged;
                if (discovered != m_discovered.end())
                {
                    discovered->m_description.m_source = source;
                    for (auto& field: discovered->m_description.m_settings)
                        field.m_value = merged.contains(field.m_name) ? merged.at(field.m_name) : "";
                }
                m_logger.info(name + ": settings saved to " + source.string() + "; extension remains stopped.");
                return Report::note("Settings applied");
            }
            catch (const std::exception&)
            {
                return refusedWrite(m_logger, name, "could not save its configuration fragment");
            }
        }
        source = (*loaded)->m_source;
        if (source.empty())
        {
            return refusedWrite(m_logger, name, "its configuration entry has no file to write back to");
        }

        // The mask the screen was shown is what the screen sends back for an untouched secret.
        // Writing it would replace a password with a row of asterisks.
        if ((*loaded)->m_table != nullptr && (*loaded)->m_table->settings != nullptr)
        {
            const std::scoped_lock settingsLock((*loaded)->m_settingsLock);
            for (size_t at = 0; at < (*loaded)->m_table->setting_count; ++at)
            {
                const auto& declared = (*loaded)->m_table->settings[at];
                if (declared.type != XMQ_SETTING_SECRET || declared.name == nullptr)
                {
                    continue;
                }
                const auto incoming = merged.find(declared.name);
                if (incoming == merged.end() || incoming->second != secretMask)
                {
                    continue;
                }
                if (const auto held = (*loaded)->m_settings.find(declared.name);
                    held != (*loaded)->m_settings.end())
                {
                    incoming->second = held->second;
                }
                else
                {
                    merged.erase(incoming);
                }
            }

            // A declared format the extension cannot work without. Checked here as well as in the
            // interface, because the interface is not the only way settings arrive: a value written
            // by a script must be refused for the same reason, and named so that the person reading
            // the answer knows which field and what shape it wanted.
            for (size_t at = 0; at < (*loaded)->m_table->setting_count; ++at)
            {
                const auto& declared = (*loaded)->m_table->settings[at];
                if (declared.name == nullptr)
                {
                    continue;
                }
                const auto incoming = merged.find(declared.name);
                if (incoming == merged.end() || incoming->second.empty())
                {
                    // Not set: the extension's own default applies, which is not a value to judge.
                    continue;
                }

                const bool list = declared.type == XMQ_SETTING_LIST;
                std::vector<std::string> items;
                if (list)
                {
                    if (!parseStringList(incoming->second, items))
                    {
                        return refusedWrite(m_logger, name,
                                            string(declared.name) + " must be a JSON array of strings");
                    }
                    if (items.empty())
                    {
                        // An empty list is how the interface says "not set": the declared default
                        // applies, so the key leaves the file rather than being written as [].
                        merged.erase(incoming);
                        continue;
                    }
                }

                if (declared.pattern == nullptr || *declared.pattern == '\0')
                {
                    continue;
                }
                try
                {
                    // Anchored, so a pattern says what the whole value may be and not merely what
                    // it may contain. For a list it is the item that has to match, because that is
                    // what the extension sees and what the person edits.
                    const RegularExpression expression(string("^(?:") + declared.pattern + ")$");
                    const auto check = [&](const std::string& value)
                    {
                        if (value.empty() || !expression.matches(value))
                        {
                            const string what = list ? string(declared.name) + " has an item that must match "
                                                     : string(declared.name) + " must match ";
                            return refusedWrite(m_logger, name, what + declared.pattern);
                        }
                        return Report {};
                    };
                    if (list)
                    {
                        for (const auto& item: items)
                        {
                            if (auto refusal = check(item); refusal.failed())
                            {
                                return refusal;
                            }
                        }
                    }
                    else if (auto refusal = check(incoming->second); refusal.failed())
                    {
                        return refusal;
                    }
                }
                catch (const Exception& e)
                {
                    return refusedWrite(m_logger, name,
                                        string("the pattern declared for ") + declared.name +
                                            " is not a valid regular expression: " + e.what());
                }
            }
        }
    }

    // A data integration keeps its settings in xmq_extension_instance, not in a fragment. The values
    // have passed the same validation as file-backed settings before reaching here.
    const auto dbLoaded = ranges::find_if(m_loaded, [&name](const auto& candidate)
    {
        return candidate->identity() == name;
    });
    if (dbLoaded != m_loaded.end() && (*dbLoaded)->m_fromDatabase && m_dataIntegrationStore)
    {
        auto row = m_dataIntegrationStore->find((*dbLoaded)->m_name, (*dbLoaded)->m_extensionInstance);
        if (!row)
        {
            return refusedWrite(m_logger, name, "its row is no longer in the database");
        }
        row->m_settings = merged;
        try
        {
            m_dataIntegrationStore->update(*row);
        }
        catch (const Exception& error)
        {
            return refusedWrite(m_logger, name, error.what());
        }
        {
            const std::scoped_lock settingsLock((*dbLoaded)->m_settingsLock);
            (*dbLoaded)->m_settings = merged;
        }
        return Report::note("Settings applied");
    }

    try
    {
        Buffer content;
        content.loadFromFile(source);

        xdoc::Document document;
        document.load(content);

        auto found = false;
        for (const auto& node: document.root()->nodes("extensions"))
        {
            if (!nodeIsIdentity(node, name))
            {
                continue;
            }

            // Replaced wholesale rather than merged: a key the screen no longer sends is a key the
            // operator removed, and merging would make removal impossible.
            auto settingsNode = node->findFirst("settings", xdoc::SearchMode::Recursive);
            if (!settingsNode)
            {
                settingsNode = node->pushNode("settings");
            }
            settingsNode->clear();
            for (const auto& [key, value]: merged)
            {
                settingsNode->set(key, value);
            }
            found = true;
            break;
        }

        if (!found)
        {
            return refusedWrite(m_logger, name, source.string() + " no longer holds an entry for it");
        }

        Buffer written;
        document.exportTo(xdoc::DataFormat::JSON, written, true);
        written.saveToFile(source);

        // The same restriction the broker's own configuration gets: this file holds connection URIs
        // with passwords in them.
        error_code errorCode;
        filesystem::permissions(source,
                                filesystem::perms::owner_read | filesystem::perms::owner_write |
                                filesystem::perms::group_read,
                                filesystem::perm_options::replace, errorCode);
    }
    catch (const Exception& e)
    {
        return refusedWrite(m_logger, name, "could not write " + source.string() + ": " + e.what());
    }

    // Apply does not reload a stopped extension. Reflect the saved values in the control response
    // rather than returning the settings from its last start attempt. If the extension was loaded
    // but left unstarted for lack of a required setting, and that setting has now arrived, this is
    // the moment to start it - no separate second Enable is needed.
    Report report;
    {
        const std::scoped_lock lock(m_loadedLock);
        const auto loaded = ranges::find_if(m_loaded, [&name](const auto& candidate)
        {
            return candidate->identity() == name;
        });
        if (loaded != m_loaded.end() && !(*loaded)->m_started)
        {
            {
                const std::scoped_lock settingsLock((*loaded)->m_settingsLock);
                (*loaded)->m_settings = merged;
            }
            const auto missing = missingRequiredSettings((*loaded)->m_table, (*loaded)->m_settings);
            const auto allConfigured = configured(m_configurationPath);
            const auto fileEntry = ranges::find_if(allConfigured, [&name](const auto& candidate)
            {
                return candidate.m_name == name && candidate.m_extensionInstance.empty();
            });
            const bool enabledInFile = fileEntry == allConfigured.end() || fileEntry->m_enabled;
            if (enabledInFile && missing.empty())
            {
                takeLastError(**loaded);
                if ((*loaded)->m_table->start != nullptr &&
                    (*loaded)->m_table->start((*loaded)->m_instance) != XMQ_OK)
                {
                    const auto reason = takeLastError(**loaded);
                    (*loaded)->m_table->destroy((*loaded)->m_instance);
                    (*loaded)->m_instance = nullptr;
                    report += Report::problem("configuration " + name + ": refused to start.\n\n" + reason + ".");
                }
                else
                {
                    (*loaded)->m_started = true;
                    publishActiveUnlocked();
                    startWorkerThreads();
                    report += Report::note("configuration " + name + ": started.");
                }
            }
        }
    }

    const auto written = name + ": settings written to " + source.string() + ".";
    m_logger.info(written);
    // The log keeps the file path for diagnosis; the screen only needs the outcome.
    report += Report::note("Settings applied");
    return report;
}

ExtensionHost::Report ExtensionHost::renameInstance(const string& name, const string& extensionInstance,
                                                     const string& displayName)
{
    const auto identity = identityOf(name, extensionInstance);
    if (displayName.empty())
    {
        return refusedWrite(m_logger, identity, "a data integration needs a name");
    }
    if (m_dataIntegrationStore && m_dataIntegrationStore->nameTaken(displayName, extensionInstance))
    {
        return refusedWrite(m_logger, identity,
                            "a data integration named '" + displayName + "' already exists on this node");
    }
    if (m_dataIntegrationStore)
    {
        try
        {
            m_dataIntegrationStore->setName(name, extensionInstance, displayName);
        }
        catch (const Exception& error)
        {
            return refusedWrite(m_logger, identity, error.what());
        }
    }
    const std::scoped_lock lock(m_loadedLock);
    auto changed = false;
    for (const auto& loaded: m_loaded)
    {
        if (loaded->identity() == identity)
        {
            loaded->m_displayName = displayName;
            changed = true;
        }
    }
    for (auto& configured: m_configuredOnly)
    {
        if (configured.identity() == identity)
        {
            configured.m_displayName = displayName;
            changed = true;
        }
    }
    if (!changed)
    {
        return refusedWrite(m_logger, identity, "no such data integration");
    }
    return Report::note(identity + ": renamed to " + displayName + ".");
}

ExtensionHost::Report ExtensionHost::removeInstance(const string& name, const string& extensionInstance)
{
    const auto identity = identityOf(name, extensionInstance);
    bool       loaded = false;
    bool       started = false;
    {
        const std::scoped_lock lock(m_loadedLock);
        const auto found = ranges::find_if(m_loaded, [&](const auto& candidate)
        {
            return candidate->identity() == identity;
        });
        loaded = found != m_loaded.end();
        started = loaded && (*found)->m_started;
        if (!loaded && ranges::none_of(m_configuredOnly, [&](const auto& candidate)
        {
            return candidate.identity() == identity;
        }))
        {
            return refusedWrite(m_logger, identity, "no such data integration");
        }
    }

    // The queue is owned by this settings set alone. Remember its path before the instance and
    // its settings are gone, and remove it only after the row has been deleted successfully.
    string queuePath;
    {
        const std::scoped_lock lock(m_loadedLock);
        const auto found = ranges::find_if(m_loaded, [&](const auto& candidate)
        {
            return candidate->identity() == identity;
        });
        if (found != m_loaded.end())
        {
            const std::scoped_lock settingsLock((*found)->m_settingsLock);
            if (const auto setting = (*found)->m_settings.find("delivery_queue_path");
                setting != (*found)->m_settings.end())
            {
                queuePath = setting->second;
            }
        }
    }
    if (queuePath.empty() && m_dataIntegrationStore)
    {
        if (const auto row = m_dataIntegrationStore->find(name, extensionInstance))
        {
            if (const auto setting = row->m_settings.find("delivery_queue_path");
                setting != row->m_settings.end())
            {
                queuePath = setting->second;
            }
        }
    }

    auto report = Report {};
    if (started)
    {
        report += disable(identity); // takes the lock itself, so never call it while holding it
        if (report.failed())
        {
            return report;
        }
    }

    if (m_dataIntegrationStore)
    {
        try
        {
            m_dataIntegrationStore->remove(name, extensionInstance);
        }
        catch (const Exception& error)
        {
            return refusedWrite(m_logger, identity, error.what());
        }
    }
    {
        const std::scoped_lock lock(m_loadedLock);
        std::erase_if(m_loaded, [&](const auto& candidate) { return candidate->identity() == identity; });
        std::erase_if(m_configuredOnly, [&](const auto& candidate) { return candidate.identity() == identity; });
        publishActiveUnlocked();
    }
    if (!queuePath.empty())
    {
        error_code errorCode;
        const filesystem::path file(queuePath);
        if (file.is_absolute())
        {
            for (const auto& suffix: {"", ".owner", "-wal", "-shm"})
            {
                filesystem::remove(filesystem::path(queuePath + suffix), errorCode);
            }
            report += Report::note(identity + ": delivery queue at " + queuePath + " removed.");
        }
    }
    report += Report::note(identity + ": removed.");
    return report;
}

ExtensionHost::Report ExtensionHost::addInstance(const string& name, const string& extensionInstance,
                                                   const string& displayName)
{
    if (name.empty() || extensionInstance.empty() || extensionInstance.size() > 64 ||
        extensionInstance.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") !=
            string::npos)
    {
        return refusedWrite(m_logger, name + "/" + extensionInstance,
                            "the ExtensionInstance must use letters, digits, '-' or '_', and at most 64 characters");
    }

    const auto identity = identityOf(name, extensionInstance);
    if (displayName.empty())
    {
        return refusedWrite(m_logger, identity, "a data integration needs a name");
    }
    auto fresh = Configured {};
    if (m_dataIntegrationStore)
    {
        if (m_dataIntegrationStore->nameTaken(displayName))
        {
            return refusedWrite(m_logger, identity,
                                "a data integration named '" + displayName + "' already exists on this node");
        }
        ConfigurationStore::Row row;
        row.m_extension = name;
        row.m_extensionInstance = extensionInstance;
        row.m_name = displayName;
        try
        {
            m_dataIntegrationStore->insert(row);
        }
        catch (const Exception& error)
        {
            return refusedWrite(m_logger, identity, error.what());
        }
        fresh.m_name = row.m_extension;
        fresh.m_extensionInstance = row.m_extensionInstance;
        fresh.m_displayName = row.m_name;
        fresh.m_fromDatabase = true;
        fresh.m_enabled = true;
        // The library is the one the first settings set of this extension uses.
        {
            const std::scoped_lock lock(m_loadedLock);
            const auto loaded = ranges::find_if(m_loaded, [&](const auto& candidate)
            {
                return candidate->m_name == name;
            });
            const auto stopped = ranges::find_if(m_configuredOnly, [&](const auto& candidate)
            {
                return candidate.m_name == name;
            });
            if (loaded == m_loaded.end() && stopped == m_configuredOnly.end())
            {
                m_dataIntegrationStore->remove(name, extensionInstance);
                return refusedWrite(m_logger, identity, "no such extension is configured");
            }
            fresh.m_library = loaded != m_loaded.end() ? (*loaded)->m_library : stopped->m_library;
        }
        {
            const std::scoped_lock lock(m_loadedLock);
            m_configuredOnly.push_back(fresh);
        }
        auto report = enable(fresh);
        if (report.failed())
        {
            m_dataIntegrationStore->remove(name, extensionInstance);
            const std::scoped_lock lock(m_loadedLock);
            std::erase_if(m_configuredOnly, [&](const auto& candidate) { return candidate.identity() == identity; });
        }
        return report;
    }
    {
        const std::scoped_lock lock(m_loadedLock);
        auto                   libraryOf = [&](const auto& candidate) { return candidate.m_name == name; };
        const auto             loaded = ranges::find_if(m_loaded, [&](const auto& candidate)
        {
            return libraryOf(*candidate);
        });
        const auto stopped = ranges::find_if(m_configuredOnly, libraryOf);
        if (loaded == m_loaded.end() && stopped == m_configuredOnly.end())
        {
            return refusedWrite(m_logger, identity, "no such extension is configured");
        }
        if (ranges::any_of(m_loaded, [&](const auto& candidate) { return candidate->identity() == identity; }) ||
            ranges::any_of(m_configuredOnly, [&](const auto& candidate) { return candidate.identity() == identity; }))
        {
            return refusedWrite(m_logger, identity, "a settings set with this ExtensionInstance already exists");
        }
        fresh.m_name = name;
        fresh.m_extensionInstance = extensionInstance;
        fresh.m_library = loaded != m_loaded.end() ? (*loaded)->m_library : stopped->m_library;
        fresh.m_enabled = true;
    }

    const auto directory = configurationDirectoryFor(m_configurationPath);
    if (directory.empty())
    {
        return refusedWrite(m_logger, identity, "the broker's configuration path is unknown");
    }
    error_code errorCode;
    filesystem::create_directories(directory, errorCode);
    const auto fragment = directory / ("90-" + fragmentStem(identity) + ".conf");
    if (filesystem::exists(fragment, errorCode))
    {
        return refusedWrite(m_logger, identity, "the configuration fragment already exists");
    }
    {
        std::ofstream out(fragment);
        out << "{\n  \"extensions\": [{\n"
            << "    \"name\": \"" << name << "\",\n"
            << "    \"extension_instance\": \"" << extensionInstance << "\",\n"
            << "    \"library\": \"" << fresh.m_library.generic_string() << "\",\n"
            << "    \"enabled\": true,\n    \"required\": false,\n"
            << "    \"settings\": {}\n"
            << "  }]\n}\n";
        out.close();
        if (!out)
        {
            filesystem::remove(fragment, errorCode);
            return refusedWrite(m_logger, identity, "could not write " + fragment.string());
        }
    }
    filesystem::permissions(fragment, filesystem::perms::owner_read | filesystem::perms::owner_write |
                                          filesystem::perms::group_read,
                            errorCode);
    fresh.m_source = fragment;

    {
        const std::scoped_lock lock(m_loadedLock);
        m_configuredOnly.push_back(fresh);
    }
    auto report = enable(fresh);
    if (report.failed())
    {
        filesystem::remove(fragment, errorCode);
        const std::scoped_lock lock(m_loadedLock);
        std::erase_if(m_configuredOnly, [&](const auto& candidate) { return candidate.identity() == identity; });
    }
    return report;
}

ExtensionHost::Report ExtensionHost::enableExtension(const string& name)
{
    auto report = writeEnabled(name, true);
    if (report.failed())
    {
        return report;
    }
    bool found = false;
    for (const auto& configured: configured(m_configurationPath))
    {
        if (configured.m_name != name || !configured.m_enabled)
        {
            continue;
        }
        found = true;
        bool running = false;
        {
            const std::scoped_lock lock(m_loadedLock);
            const auto loaded = ranges::find_if(m_loaded, [&](const auto& candidate)
            {
                return candidate->identity() == configured.identity();
            });
            running = loaded != m_loaded.end() && (*loaded)->m_started;
        }
        if (!running)
        {
            report += enable(configured);
        }
    }
    if (!found)
    {
        report += Report::problem(name + ": no enabled configuration of this extension was found.");
    }
    return report;
}

ExtensionHost::Report ExtensionHost::disableExtension(const string& name)
{
    // Persist the broker-wide switch before stopping anything: a restart must not bring a
    // configuration back just because the user had enabled it before.
    auto report = writeEnabled(name, false);
    if (report.failed())
    {
        return report;
    }

    vector<string> running;
    {
        const std::scoped_lock lock(m_loadedLock);
        for (const auto& loaded: m_loaded)
        {
            if (loaded->m_name == name && loaded->m_started)
            {
                running.push_back(loaded->identity());
            }
        }
    }
    for (const auto& identity: running)
    {
        report += disable(identity);
    }
    return report;
}

ExtensionHost::Report ExtensionHost::enable(const Configured& configured)
{
    Loaded* found = nullptr;
    {
        const std::scoped_lock lock(m_loadedLock);
        for (const auto& candidate: m_loaded)
        {
            if (candidate->identity() == configured.identity())
            {
                found = candidate.get();
                break;
            }
        }

        if (found != nullptr && found->m_started)
        {
            return Report::note(configured.identity() + ": already running.");
        }

        if (found == nullptr)
        {
            std::string reason;
            auto loaded = load(configured, &reason);
            if (!loaded)
                return Report::problem(configured.identity() + ": " +
                    (reason.empty() ? "could not load the extension; see the broker log." : reason));
            std::erase_if(m_configuredOnly, [&configured](const auto& candidate)
            {
                return candidate.identity() == configured.identity();
            });
            m_loaded.push_back(std::move(loaded));
            found = m_loaded.back().get();
        }
        else
        {
            // Switched off earlier: the library is still mapped, only the instance was destroyed.
            // The settings are taken again, because they may have been edited while it was off.
            {
                const std::scoped_lock settingsLock(found->m_settingsLock);
                found->m_settings = configured.m_settings;
            }

            takeLastError(*found);
            found->m_instance = found->m_table->create(&found->m_hostTable);
            if (found->m_instance == nullptr)
            {
                const auto reason = takeLastError(*found);
                return Report::problem(configured.m_name + ": could not be created again." +
                    (reason.empty() ? string{} : "\n\n" + reason));
            }
        }

        // Enabling makes the library available; starting a configuration is a separate step that
        // needs its own settings. A HTTP authenticator without an endpoint, for example, has
        // nothing to ask and can only refuse to start - so leave the configuration loaded and say
        // what is still needed.
        const auto missing = missingRequiredSettings(found->m_table, configured.m_settings);
        if (!missing.empty())
        {
            const auto names = joinNames(missing);
            m_logger.info(configured.identity() + ": loaded; no configuration starts until " + names + ".");
            return Report::note(configured.identity() + ": loaded; set " + names +
                                " before this configuration can start.");
        }

        takeLastError(*found);
        if (found->m_table->start != nullptr && found->m_table->start(found->m_instance) != XMQ_OK)
        {
            const auto reason = takeLastError(*found);
            // Destroyed rather than left half-alive: an instance whose start() failed has said it
            // cannot work, and keeping it would put it in the snapshot on the next attempt.
            found->m_table->destroy(found->m_instance);
            found->m_instance = nullptr;
            if (!reason.empty())
            {
                return Report::problem(configured.m_name + ": refused to start.\n\n" + reason + ".");
            }
            return Report::problem(configured.m_name + ": refused to start, see the log.");
        }

        // Only now, and never before start(): an extension in the snapshot is one the broker may
        // ask anything of, at once, from another thread.
        found->m_started = true;
        publishActiveUnlocked();
    }

    // The threads the capabilities need may not exist yet - nothing declared them when the broker
    // started. Started here rather than in start(), which is for the initial load.
    startWorkerThreads();

    m_logger.info("configuration " + configured.identity() + ": started.");
    return Report::note("configuration " + configured.identity() + ": started.");
}

ExtensionHost::Report ExtensionHost::disable(const string& name)
{
    Loaded* found = nullptr;
    {
        const std::scoped_lock lock(m_loadedLock);
        for (const auto& candidate: m_loaded)
        {
            if (candidate->identity() == name)
            {
                found = candidate.get();
                break;
            }
        }

        if (found == nullptr || !found->m_started)
        {
            return Report::note(name + ": not running.");
        }
        if (found->m_required)
        {
            // The broker does not serve MQTT without it, so this would be a way to stop serving
            // that does not say it is one.
            return Report::problem(name +
                                   ": required by the configuration - change that and restart if it should go.");
        }

        // Out of the snapshot first: nothing new reaches it from here on, which is what makes the
        // wait below finite.
        found->m_started = false;
        publishActiveUnlocked();
    }

    if (!quiesce(*found, m_logger))
    {
        // Left off but not stopped. Its instance leaks until the broker restarts, which is the
        // recoverable half of the choice.
        // Switched off as asked, but quiescing timed out - abnormal, and the operator has to
        // be told rather than shown a plain success.
        return Report::problem(name + ": switched off, but calls are still inside it - not stopped.");
    }

    if (found->m_table->stop != nullptr && found->m_table->stop(found->m_instance) != XMQ_OK)
    {
        m_logger.warning(name + ": stop() reported a failure.");
    }
    found->m_table->destroy(found->m_instance);
    found->m_instance = nullptr;

    m_logger.info(name + ": stopped.");
    return Report::note(name + ": stopped.");
}

void ExtensionHost::unload(Loaded& loaded)
{
    // Before stop(): the tap threads are inside the extension's callbacks, and stop() releases
    // what those calls are using.
    stopTap(loaded);
    stopLogTap(loaded);

    // Said at shutdown because there is nowhere else to see it: a tap that fell behind dropped
    // records silently, by design, and the totals are the only trace.
    if (const auto messages = loaded.m_messagesDelivered.load(std::memory_order_relaxed) +
                              loaded.m_messagesDropped.load(std::memory_order_relaxed);
        messages > 0)
    {
        m_logger.info(format("{}: {} messages delivered, {} dropped.",
                             loaded.m_name,
                             loaded.m_messagesDelivered.load(std::memory_order_relaxed),
                             loaded.m_messagesDropped.load(std::memory_order_relaxed)));
    }
    if (const auto records = loaded.m_logsDelivered.load(std::memory_order_relaxed) +
                             loaded.m_logsDropped.load(std::memory_order_relaxed);
        records > 0)
    {
        m_logger.info(format("{}: {} log records delivered, {} dropped.", loaded.m_name,
                             loaded.m_logsDelivered.load(std::memory_order_relaxed),
                             loaded.m_logsDropped.load(std::memory_order_relaxed)));
    }

    if (loaded.m_started && loaded.m_table != nullptr && loaded.m_table->stop != nullptr)
    {
        loaded.m_table->stop(loaded.m_instance);
        loaded.m_started = false;
    }
    if (loaded.m_instance != nullptr && loaded.m_table != nullptr && loaded.m_table->destroy != nullptr)
    {
        loaded.m_table->destroy(loaded.m_instance);
        loaded.m_instance = nullptr;
    }
    if (loaded.m_handle != nullptr)
    {
        closeLibrary(loaded.m_handle);
        loaded.m_handle = nullptr;
    }
}

void ExtensionHost::publishEvent(const xmq_event_type  type, const string_view     clientId,
                                 const string_view     username, const string_view topic,
                                 const size_t          payloadSize, const uint8_t  qos, const bool retain,
                                 const EventAttributes attributes)
{
    if (!m_watching.load(std::memory_order_relaxed))
    {
        return;
    }

    // The subject this event belongs to may be switched off. One relaxed load, in front of the
    // three string copies below - which is the whole point on the publish path, where this runs
    // once per message.
    if ((m_enabledEvents.load(std::memory_order_relaxed) & subjectBit(subjectOf(type))) == 0)
    {
        return;
    }

    // The bound is the whole point. Every caller of this is on a thread that carries messages, and
    // an observer that stops consuming must cost events rather than memory or delivery.
    if (m_queued.load(std::memory_order_relaxed) >= MaxQueuedEvents)
    {
        m_dropped.fetch_add(1, std::memory_order_relaxed);
        return;
    }

    QueuedEvent queued{.m_type = type,
                       .m_timestampUs = nowMicroseconds(),
                       .m_clientId = string(clientId),
                       .m_username = string(username),
                       .m_topic = string(topic),
                       .m_payloadSize = payloadSize,
                       .m_qos = qos,
                       .m_retain = retain};

    // One relaxed load when nobody asked for anything, which is the ordinary case and the one on
    // the publish path: an attribute offered here is not copied unless some extension wants it.
    if (const auto wanted = m_wantedAttributes.load(std::memory_order_relaxed);
        wanted != 0)
    {
        for (const auto& attribute: attributes)
        {
            if ((wanted & attributeBit(attribute.m_name)) != 0)
            {
                queued.m_attributes.emplace_back(attribute.m_name, attribute.m_value);
            }
        }
    }

    m_queued.fetch_add(1, std::memory_order_relaxed);
    m_events.push_back(std::move(queued));
}

void ExtensionHost::publishError(const LogSubject  subject, const string_view      reason,
                                 const string_view message, const string_view      clientId,
                                 const string_view username, const EventAttributes attributes)
{
    if (!m_watching.load(std::memory_order_relaxed) ||
        (m_enabledEvents.load(std::memory_order_relaxed) & subjectBit(subject)) == 0)
    {
        return;
    }

    if (m_queued.load(std::memory_order_relaxed) >= MaxQueuedEvents)
    {
        m_dropped.fetch_add(1, std::memory_order_relaxed);
        return;
    }

    QueuedEvent queued{.m_type = XMQ_EVENT_ERROR,
                       .m_timestampUs = nowMicroseconds(),
                       .m_clientId = string(clientId),
                       .m_username = string(username)};

    // Taken whether or not anybody asked: these three are what the event says, not extra facts
    // about it, and an error an extension cannot identify is worse than no error at all.
    queued.m_attributes.emplace_back(errorSubjectAttribute, to_string(subject));
    queued.m_attributes.emplace_back(errorReasonAttribute, reason);
    queued.m_attributes.emplace_back(errorMessageAttribute, message);

    if (const auto wanted = m_wantedAttributes.load(std::memory_order_relaxed);
        wanted != 0)
    {
        for (const auto& attribute: attributes)
        {
            if ((wanted & attributeBit(attribute.m_name)) != 0)
            {
                queued.m_attributes.emplace_back(attribute.m_name, attribute.m_value);
            }
        }
    }

    m_queued.fetch_add(1, std::memory_order_relaxed);
    m_events.push_back(std::move(queued));
}

void ExtensionHost::authenticateEnhanced(EnhancedRequest request,
                                         std::function<void(EnhancedDecision, std::string challenge, std::shared_ptr<AclGroup>)> answer)
{
    if (!m_enhancedAuthenticating.load(std::memory_order_relaxed))
    {
        answer(EnhancedDecision::NotHandled, {}, nullptr);
        return;
    }

    m_enhancements.push_back(PendingEnhancedAuth{.m_request = std::move(request), .m_answer = std::move(answer)});
}

ExtensionHost::EnhancedDecision ExtensionHost::askEnhancedAuthenticators(const EnhancedRequest& request, std::string& challenge)
{
    const xmq_enhanced_request wire{
        .client_id = {.data = request.m_clientId.c_str(), .length = request.m_clientId.size()},
        .username = {.data = request.m_username.c_str(), .length = request.m_username.size()},
        .password = {.data = request.m_password.c_str(), .length = request.m_password.size()},
        .remote_address = {.data = request.m_remoteAddress.c_str(), .length = request.m_remoteAddress.size()},
        .protocol_version = request.m_protocolVersion,
        .encrypted = static_cast<uint8_t>(request.m_encrypted ? 1 : 0),
        .is_reauth = static_cast<uint8_t>(request.m_isReauth ? 1 : 0),
        .method = {.data = request.m_method.c_str(), .length = request.m_method.size()},
        .method_data = {.data = request.m_methodData.c_str(), .length = request.m_methodData.size()},
        .reserved = {}};

    const auto* active = m_active.load(std::memory_order_acquire);
    if (active == nullptr)
    {
        return EnhancedDecision::NotHandled;
    }

    for (auto* loaded: *active)
    {
        const auto* enhanced = enhancedAuthenticatorOfTable(*loaded->m_table);
        if (enhanced == nullptr || enhanced->authenticate_step == nullptr)
        {
            continue;
        }

        // Not the step this extension handles: an unmatched method must not be answered here.
        if (request.m_method.empty())
        {
            return EnhancedDecision::NotHandled;
        }

        const InFlight inFlight(loaded->m_inFlight);

        constexpr auto challengeBufferSize = 4096;
        char challengeBuffer[challengeBufferSize];
        size_t challengeLength = 0;
        const auto decision = enhanced->authenticate_step(loaded->m_instance, &wire,
                                                        challengeBuffer, challengeBufferSize,
                                                        &challengeLength);
        if (decision == XMQ_ENHANCED_NOT_HANDLED)
        {
            continue;
        }
        if (decision == XMQ_ENHANCED_CONTINUE)
        {
            if (challengeLength > challengeBufferSize)
            {
                challengeLength = challengeBufferSize;
            }
            challenge.assign(challengeBuffer, challengeLength);
            return EnhancedDecision::Continue;
        }
        if (decision == XMQ_ENHANCED_ALLOW)
        {
            return EnhancedDecision::Allow;
        }
        if (decision == XMQ_ENHANCED_DENY)
        {
            return EnhancedDecision::Deny;
        }
        return EnhancedDecision::SubsystemError;
    }

    return EnhancedDecision::NotHandled;
}

void ExtensionHost::authenticate(AuthRequest request,
                                 function<void(AuthDecision, shared_ptr<AclGroup>, std::string)> answer)
{
    if (!m_authenticating.load(std::memory_order_relaxed) && !m_authorizing.load(std::memory_order_relaxed))
    {
        answer(AuthDecision::NotHandled, nullptr, std::string{});
        return;
    }

    // ABI 1.9: try inline authentication on this thread first. An extension that can answer here
    // - a cache hit - skips the queue push, condition wake and thread hop.
    const xmq_auth_request wire{
        .client_id = {.data = request.m_clientId.c_str(), .length = request.m_clientId.size()},
        .username = {.data = request.m_username.c_str(), .length = request.m_username.size()},
        .password = {.data = request.m_password.c_str(), .length = request.m_password.size()},
        .remote_address = {.data = request.m_remoteAddress.c_str(), .length = request.m_remoteAddress.size()},
        .protocol_version = request.m_protocolVersion,
        .encrypted = static_cast<uint8_t>(request.m_encrypted ? 1 : 0),
        .reserved = {}};

    const auto* active = m_active.load(std::memory_order_acquire);
    if (active != nullptr)
    {
        for (auto* loaded: *active)
        {
            const auto* authenticator = authenticatorOfTable(*loaded->m_table);
            if (authenticator == nullptr || authenticator->authenticate_inline == nullptr)
            {
                continue;
            }

            const InFlight inFlight(loaded->m_inFlight);
            const xmq_auth_decision decision = authenticator->authenticate_inline(loaded->m_instance, &wire);
            if (decision != XMQ_AUTH_NOT_HANDLED)
            {
                m_inlineAuthentications.fetch_add(1, std::memory_order_relaxed);
                answer(decision == XMQ_AUTH_ALLOW ? AuthDecision::Allow : AuthDecision::Deny, nullptr, loaded->m_name);
                return;
            }
        }
    }

    if (m_queuedAuthentications.load(std::memory_order_relaxed) >=
        m_maxQueuedAuthentications.load(std::memory_order_relaxed))
    {
        // Every authentication thread is inside somebody else's library and the queue behind them
        // is full. There is no answer to be had, and "we could not check" has exactly one safe
        // reading.
        m_refusedAuthentications.fetch_add(1, std::memory_order_relaxed);
        answer(AuthDecision::Unavailable, nullptr, std::string{});
        return;
    }

    m_queuedAuthentications.fetch_add(1, std::memory_order_relaxed);
    m_authentications.push_back(PendingAuth{.m_request = std::move(request), .m_answer = std::move(answer)});
}

void ExtensionHost::recheck(const std::string& extensionName, AuthRequest request,
                           std::function<void(AuthDecision, std::string)> answer)
{
    if (!m_authenticating.load(std::memory_order_relaxed))
    {
        answer(AuthDecision::NotHandled, std::string{});
        return;
    }

    // Only the named extension is asked: a re-check is a named question, not a broadcast, and an
    // extension that does not speak for this session must not hear about it.
    m_rechecks.push_back(PendingRecheck{.m_extensionName = extensionName, .m_request = std::move(request), .m_answer = std::move(answer)});
}

ExtensionHost::AuthDecision ExtensionHost::askRecheck(const std::string& extensionName, const AuthRequest& request, std::string& answeringExtension)
{
    answeringExtension.clear();
    const xmq_auth_request wire{
        .client_id = {.data = request.m_clientId.c_str(), .length = request.m_clientId.size()},
        .username = {.data = request.m_username.c_str(), .length = request.m_username.size()},
        .password = {.data = request.m_password.c_str(), .length = request.m_password.size()},
        .remote_address = {.data = request.m_remoteAddress.c_str(), .length = request.m_remoteAddress.size()},
        .protocol_version = request.m_protocolVersion,
        .encrypted = static_cast<uint8_t>(request.m_encrypted ? 1 : 0),
        .reserved = {}};

    const auto* active = m_active.load(std::memory_order_acquire);
    if (active == nullptr)
    {
        return AuthDecision::NotHandled;
    }
    for (auto* loaded: *active)
    {
        if (loaded->m_name != extensionName)
        {
            continue;
        }
        const auto* recheckAuthenticator = recheckAuthenticatorOfTable(*loaded->m_table);
        if (recheckAuthenticator == nullptr || recheckAuthenticator->recheck == nullptr)
        {
            return AuthDecision::NotHandled;
        }

        const InFlight inFlight(loaded->m_inFlight);
        const xmq_auth_decision decision = recheckAuthenticator->recheck(loaded->m_instance, &wire);
        switch (decision)
        {
            case XMQ_AUTH_ALLOW:
                loaded->m_admitted.fetch_add(1, std::memory_order_relaxed);
                answeringExtension = loaded->m_name;
                return AuthDecision::Allow;
            case XMQ_AUTH_DENY:
                loaded->m_refused.fetch_add(1, std::memory_order_relaxed);
                answeringExtension = loaded->m_name;
                return AuthDecision::Deny;
            case XMQ_AUTH_SUBSYSTEM_ERROR:
                loaded->m_storeErrors.fetch_add(1, std::memory_order_relaxed);
                answeringExtension = loaded->m_name;
                return AuthDecision::SubsystemError;
            default:
                return AuthDecision::NotHandled;
        }
    }
    return AuthDecision::NotHandled;
}

ExtensionHost::AuthDecision ExtensionHost::askAuthenticators(const AuthRequest& request, shared_ptr<AclGroup>& identity, std::string& answeringExtension)
{
    answeringExtension.clear();
    const xmq_auth_request wire{
        .client_id = {.data = request.m_clientId.c_str(), .length = request.m_clientId.size()},
        .username = {.data = request.m_username.c_str(), .length = request.m_username.size()},
        .password = {.data = request.m_password.c_str(), .length = request.m_password.size()},
        .remote_address = {.data = request.m_remoteAddress.c_str(), .length = request.m_remoteAddress.size()},
        .protocol_version = request.m_protocolVersion,
        .encrypted = static_cast<uint8_t>(request.m_encrypted ? 1 : 0),
        .reserved = {}};

    // Configuration order, and the first opinion wins: an operator who lists a directory before a
    // fallback means the directory to have the say.
    //
    // The snapshot, not the owning list: it holds exactly the extensions that are on, and it cannot
    // move under this loop while somebody switches one off.
    const auto* active = m_active.load(std::memory_order_acquire);
    if (active == nullptr)
    {
        return AuthDecision::NotHandled;
    }
    for (auto* loaded: *active)
    {
        const auto* authenticator = authenticatorOfTable(*loaded->m_table);
        if (authenticator == nullptr)
        {
            continue;
        }

        const InFlight inFlight(loaded->m_inFlight);
        vector<string> nativeGroups;
        const bool native = loaded->m_table->struct_size >=
            offsetof(xmq_extension, authenticate_identity) + sizeof(loaded->m_table->authenticate_identity) &&
            loaded->m_table->authenticate_identity != nullptr;
        struct Membership { vector<string>& groups; bool failed = false; } membership {nativeGroups};
        const xmq_identity_sink sink {
            .context = &membership,
            .add_group = [](void* context, const xmq_str* name) -> xmq_status {
                auto& output = *static_cast<Membership*>(context);
                if (!name || !name->data || name->length == 0 || name->length > 255 ||
                    output.groups.size() >= 64 || string_view(name->data, name->length).find('\0') != string_view::npos ||
                    string_view(name->data, name->length).starts_with("user:"))
                { output.failed = true; return XMQ_ERROR; }
                output.groups.emplace_back(name->data, name->length);
                return XMQ_OK;
            }};
        auto decision = native ? loaded->m_table->authenticate_identity(loaded->m_instance, &wire, &sink)
                               : authenticator->authenticate(loaded->m_instance, &wire);
        if (membership.failed) decision = XMQ_AUTH_SUBSYSTEM_ERROR;
        switch (decision)
        {
            case XMQ_AUTH_ALLOW:
                if (native)
                {
                    identity = make_shared<AclGroup>(this, string());
                    identity->m_nativeIdentity = true;
                    identity->m_nativeGroups = std::move(nativeGroups);
                }
                loaded->m_admitted.fetch_add(1, std::memory_order_relaxed);
                answeringExtension = loaded->m_name;
                return AuthDecision::Allow;
            case XMQ_AUTH_DENY:
                loaded->m_refused.fetch_add(1, std::memory_order_relaxed);
                answeringExtension = loaded->m_name;
                // The client id alone does not say who was refused: it is the client's own
                // invented label, and two clients can choose the same one. The username is what
                // the operator is looking for, and the client sent it.
                m_logger.info(request.m_username.empty()
                                  ? format("{} refused {} (no username).", loaded->m_name,
                                           request.m_clientId)
                                  : format("{} refused user '{}' (client {}).", loaded->m_name,
                                           request.m_username, request.m_clientId));
                return AuthDecision::Deny;
            case XMQ_AUTH_NOT_HANDLED:
                break;
            case XMQ_AUTH_SUBSYSTEM_ERROR:
                // Not passed to the next authenticator and not left to the broker's own accounts:
                // an extension that cannot read its store has not said "someone else's client",
                // it has said "I cannot tell", and treating that as an abstention would let an
                // outage admit whoever the fallback happens to know.
                loaded->m_storeErrors.fetch_add(1, std::memory_order_relaxed);
                m_logger.error(format("{} could not reach its authentication store; refusing {}.",
                                      loaded->m_name, request.m_clientId));
                answeringExtension = loaded->m_name;
                return AuthDecision::SubsystemError;
        }
    }
    return AuthDecision::NotHandled;
}

std::shared_ptr<AclGroup> ExtensionHost::resolveGroup(const AuthRequest& request, bool& refused)
{
    refused = false;
    const xmq_auth_request wire{
        .client_id = {.data = request.m_clientId.c_str(), .length = request.m_clientId.size()},
        .username = {.data = request.m_username.c_str(), .length = request.m_username.size()},
        .password = {.data = request.m_password.c_str(), .length = request.m_password.size()},
        .remote_address = {.data = request.m_remoteAddress.c_str(), .length = request.m_remoteAddress.size()},
        .protocol_version = request.m_protocolVersion,
        .encrypted = static_cast<uint8_t>(request.m_encrypted ? 1 : 0),
        .reserved = {}};

    string      groupName;
    const auto* active = m_active.load(std::memory_order_acquire);
    if (active == nullptr)
    {
        return {};
    }
    for (auto* loaded: *active)
    {
        const auto* authorizer = authorizerOfTable(*loaded->m_table);
        if (authorizer == nullptr || authorizer->resolve_group == nullptr)
        {
            continue;
        }

        array<char, MaxGroupNameLength> name{};
        const InFlight                  inFlight(loaded->m_inFlight);
        const auto                      length = authorizer->resolve_group(loaded->m_instance, &wire, name.data(), name.size());
        if (length >= name.size())
        {
            // Not cut to fit: two long names that share their beginning would become one group,
            // and each would get the other's rights.
            m_logger.error(format("{} named a {}-byte group for {}, longer than the {} bytes a group "
                                  "name may have; refusing the connection.",
                                  loaded->m_name, length, request.m_clientId, name.size() - 1));
            refused = true;
            return {};
        }
        if (length > 0)
        {
            groupName.assign(name.data(), length);
            break;
        }
    }

    // Shared with everyone else in the group, which is the point. The unnamed group is a group
    // like any other, so a client nobody recognised is also answered from cache.
    {
        const shared_lock lock(m_groupsLock);
        if (const auto found = m_groups.find(groupName); found != m_groups.end())
        {
            return found->second;
        }
    }

    const scoped_lock lock(m_groupsLock);
    auto&             group = m_groups[groupName];
    if (!group)
    {
        group = make_shared<AclGroup>(this, groupName);
    }
    return group;
}

int ExtensionHost::periodicRecheckIntervalSeconds() const
{
    int minInterval = 0;
    const auto* active = m_active.load(std::memory_order_acquire);
    if (active == nullptr)
    {
        return 0;
    }
    for (auto* loaded: *active)
    {
        if ((loaded->m_table->capabilities & XMQ_CAP_PERIODIC_RECHECK) == 0)
        {
            continue;
        }
        const auto interval = periodicRecheckIntervalSeconds(loaded->m_name);
        if (interval > 0 && (minInterval == 0 || interval < minInterval))
        {
            minInterval = interval;
        }
    }
    return minInterval;
}

int ExtensionHost::periodicRecheckIntervalSeconds(const std::string& extensionName) const
{
    const auto* active = m_active.load(std::memory_order_acquire);
    if (active == nullptr)
    {
        return 0;
    }
    for (auto* loaded: *active)
    {
        if (loaded->m_name != extensionName)
        {
            continue;
        }
        if ((loaded->m_table->capabilities & XMQ_CAP_PERIODIC_RECHECK) == 0)
        {
            return 0;
        }
        std::string value;
        {
            const std::lock_guard lock(loaded->m_settingsLock);
            if (const auto found = loaded->m_settings.find("recheck_seconds"); found != loaded->m_settings.end())
            {
                value = found->second;
            }
        }
        int parsed = 0;
        try
        {
            if (!value.empty())
            {
                std::size_t consumed = 0;
                parsed = std::stoi(value, &consumed);
                if (consumed != value.size())
                {
                    parsed = 0;
                }
            }
        }
        catch (...)
        {
            parsed = 0;
        }
        if (parsed < 0 || parsed > 86400)
        {
            return 0;
        }
        return parsed;
    }
    return 0;
}

void ExtensionHost::invalidateAcl()
{
    const shared_lock lock(m_groupsLock);
    for (const auto& [name, group]: m_groups)
    {
        group->forget();
    }
    m_logger.info("cached permissions dropped; they will be asked for again.");
}

AclDecision ExtensionHost::askAuthorizers(const string&        group, const string_view topic,
                                          const xmq_acl_action action)
{
    const xmq_str wireGroup{.data = group.c_str(), .length = group.size()};
    const xmq_str wireTopic{.data = topic.data(), .length = topic.size()};

    const auto* active = m_active.load(std::memory_order_acquire);
    if (active == nullptr)
    {
        return AclDecision::NotHandled;
    }
    for (auto* loaded: *active)
    {
        const auto* authorizer = authorizerOfTable(*loaded->m_table);
        if (authorizer == nullptr)
        {
            continue;
        }

        const InFlight inFlight(loaded->m_inFlight);
        switch (authorizer->authorize(loaded->m_instance, &wireGroup, &wireTopic, action))
        {
            case XMQ_ACL_ALLOW:
                return AclDecision::Allow;
            case XMQ_ACL_DENY:
                return AclDecision::Deny;
            case XMQ_ACL_NOT_HANDLED:
                break;
            case XMQ_ACL_SUBSYSTEM_ERROR:
                // Debug, not error: this answer is deliberately not cached, so an outage would
                // otherwise write a line for every message the group publishes. Something
                // rate-limited would be better if this ever needs to be visible by default.
                m_logger.debug([&loaded]
                {
                    return loaded->m_name + " could not reach its permission store.";
                });
                return AclDecision::SubsystemError;
        }
    }
    return AclDecision::NotHandled;
}

namespace {

/// One remembered answer, private to the thread that wrote it.
struct LocalDecision
{
    /// The group's own identity, not its address: see AclGroup::m_id for why an address will not do.
    uint64_t       m_groupId{0};
    uint64_t       m_generation{0};
    xmq_acl_action m_action{};
    AclDecision    m_decision{};
    string         m_topic;
};

/**
 * @brief A small direct-mapped cache in front of the shared one, per thread.
 *
 * The shared map is guarded by a shared_mutex, and taking a read lock is still a write: every
 * reader modifies the reader count, so the cacheline holding it bounces between cores. Measured on
 * a warm cache, that turned 17ns on one thread into 104ns aggregate on four - a check that got
 * slower the more of the broker was working, which is the wrong direction for anything on a
 * message path.
 *
 * A hit here writes nothing anywhere shared. It costs a hash, an equality test on a short string,
 * and a load of the group's generation counter, which is read-only until the rules change.
 *
 * Direct-mapped rather than associative because a miss is not a failure - it falls through to the
 * shared map, which is correct and merely slower. Sizing it is therefore a tuning choice and never
 * a correctness one.
 */
constexpr size_t                                  LocalDecisions = 256;
thread_local array<LocalDecision, LocalDecisions> localDecisions;

} // namespace


uint64_t AclGroup::nextId()
{
    // Starts at 1 so that a zero-initialised cache entry - which is what an untouched slot holds -
    // matches no group at all.
    static atomic<uint64_t> lastId{0};
    return lastId.fetch_add(1, memory_order_relaxed) + 1;
}

namespace {

size_t localSlot(const AclGroup* group, const string_view topic, const xmq_acl_action action)
{
    const auto mixed = hash<string_view>{}(topic) ^ (reinterpret_cast<uintptr_t>(group) >> 4U) ^
                       static_cast<size_t>(action) * 0x9E3779B9U;
    return mixed % LocalDecisions;
}

} // namespace

AclDecision AclGroup::authorize(const string_view topic, const xmq_acl_action action)
{
    const auto generation = m_generation.load(std::memory_order_relaxed);

    // The common case, and the only one that happens at message rate: this thread has already
    // asked about this topic for this group.
    auto& local = localDecisions[localSlot(this, topic, action)];
    if (local.m_groupId == m_id && local.m_generation == generation && local.m_action == action &&
        local.m_topic == topic)
    {
        return local.m_decision;
    }

    auto& decisions = action == XMQ_ACL_PUBLISH ? m_publish : m_subscribe;

    {
        // Not in this thread's own cache, but another thread may already have paid for the answer.
        const shared_lock lock(m_lock);
        if (const auto found = decisions.find(topic); found != decisions.end())
        {
            local = {.m_groupId = m_id,
                     .m_generation = generation,
                     .m_action = action,
                     .m_decision = found->second,
                     .m_topic = string(topic)};
            return found->second;
        }
    }

    // Asked outside the lock: authorize() is not allowed to block, but it is somebody else's code
    // and holding a lock across it would make a mistake there a broker-wide one. Two threads may
    // both ask about the same topic on the same first message; they get the same answer.
    const auto decision = m_host->askAuthorizers(m_name, topic, action);

    const scoped_lock lock(m_lock);

    // The rules may have changed while that call was outstanding. The answer still stands for this
    // operation - it is what the rules said when it was asked - but caching it now would put a
    // decision taken under the old rules into a map that forget() has just emptied, where it would
    // outlive the change and be served to every session in the group until the next one. That is
    // an access that was revoked and went on working. forget() bumps the generation under this
    // same lock, so comparing it here is enough to tell.
    if (m_generation.load(std::memory_order_relaxed) != generation)
    {
        return decision;
    }

    // A failure to reach the store says nothing about the rules, so there is nothing to remember.
    // Caching it would turn an outage of a second into a refusal lasting until the rules next
    // change, for every session in the group.
    if (decision == AclDecision::SubsystemError)
    {
        return decision;
    }

    decisions.emplace(topic, decision);
    local = {.m_groupId = m_id,
             .m_generation = generation,
             .m_action = action,
             .m_decision = decision,
             .m_topic = string(topic)};
    return decision;
}

void AclGroup::forget()
{
    const scoped_lock lock(m_lock);
    m_publish.clear();
    m_subscribe.clear();

    // Every thread's own copies are stale from here on. They are not reachable from this thread,
    // and they do not have to be: each carries the generation it was written under, and a
    // mismatch reads as a miss.
    m_generation.fetch_add(1, std::memory_order_relaxed);
}

void ExtensionHost::authenticationThread()
{
    constexpr auto waitTime = chrono::milliseconds(200);

    while (!m_terminated.load(std::memory_order_relaxed))
    {
        // Enhanced requests take priority: they are on the live AUTH exchange, which blocks a
        // session, while a queued ordinary authentication is only backlog.
        PendingEnhancedAuth enhancedPending;
        if (m_enhancements.pop_front(enhancedPending, chrono::milliseconds(0)))
        {
            if (chrono::steady_clock::now() - enhancedPending.m_queuedAt > MaxQueueWait)
            {
                if (enhancedPending.m_answer)
                {
                    enhancedPending.m_answer(EnhancedDecision::Unavailable, {}, nullptr);
                }
                continue;
            }
            std::string challenge;
            auto decision = askEnhancedAuthenticators(enhancedPending.m_request, challenge);
            shared_ptr<AclGroup> group;
            if (decision == EnhancedDecision::Allow && !enhancedPending.m_request.m_isReauth &&
                m_authorizing.load(std::memory_order_relaxed))
            {
                const auto& request = enhancedPending.m_request;
                bool refused = false;
                group = resolveGroup(AuthRequest{.m_clientId = request.m_clientId,
                                                 .m_username = request.m_username,
                                                 .m_password = request.m_password,
                                                 .m_remoteAddress = request.m_remoteAddress,
                                                 .m_protocolVersion = request.m_protocolVersion,
                                                 .m_encrypted = request.m_encrypted},
                                     refused);
                if (refused)
                {
                    decision = EnhancedDecision::Deny;
                    group.reset();
                }
            }
            if (enhancedPending.m_answer)
            {
                enhancedPending.m_answer(decision, std::move(challenge), std::move(group));
            }
            continue;
        }

        PendingRecheck pendingRecheck;
        if (m_rechecks.pop_front(pendingRecheck, chrono::milliseconds(0)))
        {
            if (chrono::steady_clock::now() - pendingRecheck.m_queuedAt > MaxQueueWait)
            {
                if (pendingRecheck.m_answer)
                {
                    pendingRecheck.m_answer(AuthDecision::Unavailable, std::string{});
                }
                continue;
            }
            std::string answeringExtension;
            const auto decision = askRecheck(pendingRecheck.m_extensionName, pendingRecheck.m_request, answeringExtension);
            if (pendingRecheck.m_answer)
            {
                pendingRecheck.m_answer(decision, std::move(answeringExtension));
            }
            continue;
        }

        PendingAuth pending;
        if (!m_authentications.pop_front(pending, waitTime))
        {
            continue;
        }
        m_queuedAuthentications.fetch_sub(1, std::memory_order_relaxed);

        // Waited too long to be worth doing. The client has either given up or is about to, and the
        // work would be a database round trip and a KDF spent on an answer nobody reads - while the
        // requests behind it wait for this thread. This is what bounds the damage a hanging store
        // does, now that the queue is deep enough not to bound it by refusing legitimate bursts.
        if (std::chrono::steady_clock::now() - pending.m_queuedAt > MaxQueueWait)
        {
            m_refusedAuthentications.fetch_add(1, std::memory_order_relaxed);
            if (pending.m_answer)
            {
                pending.m_answer(AuthDecision::Unavailable, nullptr, std::string{});
            }
            continue;
        }

        shared_ptr<AclGroup> group;
        std::string answeringExtension;
        auto decision = m_authenticating.load(std::memory_order_relaxed)
                             ? askAuthenticators(pending.m_request, group, answeringExtension)
                            : AuthDecision::NotHandled;

        // Only for a client that is getting in. Asking a directory which groups a refused client
        // belongs to is work nobody will use, and on the connect path of a client being refused.
        if (decision != AuthDecision::Deny && decision != AuthDecision::Unavailable &&
            m_authorizing.load(std::memory_order_relaxed) && !group)
        {
            bool refused = false;
            group = resolveGroup(pending.m_request, refused);
            if (refused)
            {
                decision = AuthDecision::Deny;
            }
        }

        if (pending.m_answer)
        {
            // Called on this thread rather than handed back to a receive worker: what follows a
            // decision is session setup and a CONNACK, neither of which is on a message path, and
            // bouncing it would buy a hop and lose the simplicity.
            pending.m_answer(decision, std::move(group), std::move(answeringExtension));
        }
    }
}

void ExtensionHost::deliveryThread()
{
    constexpr auto      waitTime = chrono::milliseconds(200);
    constexpr size_t    maxRound = 64;
    vector<QueuedEvent> round;

    while (!m_terminated.load(std::memory_order_relaxed))
    {
        if (!m_events.pop_front(round, maxRound, waitTime))
        {
            continue;
        }
        m_queued.fetch_sub(round.size(), std::memory_order_relaxed);

        for (const auto& queued: round)
        {
            const xmq_event event{
                .type = (uint32_t) queued.m_type,
                .timestamp_us = queued.m_timestampUs,
                .client_id = {.data = queued.m_clientId.c_str(), .length = queued.m_clientId.size()},
                .username = {.data = queued.m_username.c_str(), .length = queued.m_username.size()},
                .topic = {.data = queued.m_topic.c_str(), .length = queued.m_topic.size()},
                .payload_size = queued.m_payloadSize,
                .qos = queued.m_qos,
                .retain = static_cast<uint8_t>(queued.m_retain ? 1 : 0),
                .reserved = {}};

            // Named for the extension's event_attribute(), which arrives on this very thread and
            // is answered only for the event in hand.
            m_deliveringEvent = &event;
            m_deliveringAttributes = &queued.m_attributes;

            if (const auto* active = m_active.load(std::memory_order_acquire);
                active != nullptr)
            {
                for (auto* loaded: *active)
                {
                    if (loaded->m_table->observer != nullptr &&
                        loaded->m_table->observer->on_event != nullptr)
                    {
                        const InFlight inFlight(loaded->m_inFlight);
                        loaded->m_table->observer->on_event(loaded->m_instance, &event);
                        loaded->m_eventsDelivered.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }

            // Cleared with the event that is going out of scope: an extension that squirrelled the
            // pointer away and asks later must get nothing rather than the next event's answers.
            m_deliveringEvent = nullptr;
            m_deliveringAttributes = nullptr;
        }
    }
}
