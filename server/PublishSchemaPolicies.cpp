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

#include "PublishSchemaPolicies.h"

#include <sptk5/Buffer.h>
#include <sptk5/xdoc/Document.h>
#ifdef XMQ_SPTK_JSON_SCHEMA
#include <sptk5/xdoc/JsonSchema.h>
#endif

#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace xmq {

namespace {

#ifdef XMQ_SPTK_JSON_SCHEMA
std::vector<std::string> compileFilter(std::string_view filter)
{
    if (filter.empty() || filter.size() > 65535 || filter.find('\0') != filter.npos ||
        filter.starts_with("$share/"))
        throw std::runtime_error("expected an MQTT topic filter");

    std::vector<std::string> levels;
    for (;;)
    {
        const auto slash = filter.find('/');
        const auto level = filter.substr(0, slash);
        if (level.find_first_of("+#") != level.npos &&
            level != "+" && !(level == "#" && slash == filter.npos))
            throw std::runtime_error("invalid MQTT wildcard placement");
        levels.emplace_back(level);
        if (slash == filter.npos)
            return levels;
        filter.remove_prefix(slash + 1);
    }
}

bool matches(const std::vector<std::string>& filter, std::span<const std::string_view> topic)
{
    if (!topic.empty() && topic.front().starts_with('$') &&
        (filter.front() == "+" || filter.front() == "#"))
        return false;

    for (size_t i = 0; i < filter.size(); ++i)
    {
        const auto& level = filter[i];
        if (level == "#")
            return true;
        if (i >= topic.size() || (level != "+" && level != topic[i]))
            return false;
    }
    return filter.size() == topic.size();
}
#endif

std::vector<std::pair<std::string, std::string>> parseUserProperties(std::string_view text)
{
    std::vector<std::pair<std::string, std::string>> pairs;
    while (!text.empty())
    {
        const auto newline = text.find('\n');
        auto line = text.substr(0, newline);
        text.remove_prefix(newline == std::string_view::npos ? text.size() : newline + 1);
        if (!line.empty() && line.back() == '\r')
            line.remove_suffix(1);
        if (line.empty())
            continue;
        const auto equals = line.find('=');
        if (equals == std::string_view::npos || equals == 0)
            throw std::runtime_error("user properties are lines of key=value, got '" + std::string(line) + "'");
        pairs.emplace_back(std::string(line.substr(0, equals)), std::string(line.substr(equals + 1)));
    }
    return pairs;
}

std::string_view bytes(const sptk::Buffer& buffer)
{
    return {reinterpret_cast<const char*>(buffer.data()), buffer.size()};
}

} // namespace

struct PublishSchemaPolicies::Rules
{
#ifdef XMQ_SPTK_JSON_SCHEMA
    std::vector<std::unique_ptr<Rule>> policies;
#endif
};

PublishSchemaPolicies::PublishSchemaPolicies(std::unique_ptr<const Rules> rules)
    : m_rules(std::move(rules))
{
}

PublishSchemaPolicies::~PublishSchemaPolicies() = default;

bool PublishSchemaPolicies::empty() const
{
#ifdef XMQ_SPTK_JSON_SCHEMA
    return m_rules->policies.empty();
#else
    (void)m_rules;
    return true;
#endif
}

std::unique_ptr<const PublishSchemaPolicies> PublishSchemaPolicies::fromInputs(const std::vector<RuleInput>& inputs)
{
    if (inputs.empty())
        return nullptr;

#ifdef XMQ_SPTK_JSON_SCHEMA
    auto rules = std::make_unique<Rules>();
    for (const auto& input: inputs)
    {
        if (input.name.empty())
            throw std::runtime_error("a schema policy needs a name");
        try
        {
            auto filter = compileFilter(input.topicFilter);

            std::string schemaName = input.name;
            auto rule = std::make_unique<Rule>();
            rule->name = input.name;
            rule->filterText = input.topicFilter;
            rule->filter = std::move(filter);
            rule->schema = std::make_shared<sptk::xdoc::JsonSchema>(
                sptk::xdoc::JsonSchema::compile(input.schemaJson));
            if (input.action.empty() || input.action == "reject")
            {
                rule->action = Action::Reject;
            }
            else if (input.action == "redirect")
            {
                rule->action = Action::Redirect;
                if (input.redirectTopic.empty())
                    throw std::runtime_error("a redirect policy needs a redirect topic");
                if (input.redirectTopic.find_first_of("+#") != std::string::npos ||
                    input.redirectTopic.find('\0') != std::string::npos)
                    throw std::runtime_error("a redirect topic must be an MQTT topic name, not a filter");
                // The publish path delivers the redirect through the internal delivery path
                // (not the client PUBLISH path), so it never re-enters validation.
                rule->redirectTopic = input.redirectTopic;
                rule->userProperties = parseUserProperties(input.userProperties);
            }
            else if (input.action == "drop")
            {
                rule->action = Action::Drop;
            }
            else if (input.action == "disconnect")
            {
                rule->action = Action::Disconnect;
            }
            else
            {
                throw std::runtime_error("expected action 'reject', 'redirect', 'drop' or 'disconnect'");
            }
            if (!input.userProperties.empty() && rule->action != Action::Redirect)
                throw std::runtime_error("user properties are only supported with the redirect action");
            rules->policies.push_back(std::move(rule));
        }
        catch (const std::exception& error)
        {
            throw std::runtime_error("policy '" + input.name + "': " + error.what());
        }
    }
    return std::unique_ptr<const PublishSchemaPolicies>(new PublishSchemaPolicies(std::move(rules)));
#else
    (void)inputs;
    throw std::runtime_error("SPTK JSON Schema support is unavailable");
#endif
}

std::vector<PublishSchemaPolicies::RuleInput> PublishSchemaPolicies::readFileSchemaInputs(const std::filesystem::path& brokerConfig)
{
    if (brokerConfig.empty())
        return {};

    const auto config = brokerConfig.parent_path() / "xmq_publish_schemas.json";
    if (!std::filesystem::exists(config))
        return {};

    try
    {
        sptk::Buffer settings;
        settings.loadFromFile(config);
        const auto text = bytes(settings);
        const auto first = text.find_first_not_of(" \r\n\t");
        if (first == text.npos || text[first] != '{')
            throw std::runtime_error("expected a JSON object mapping topic filters to schema files");

        sptk::xdoc::Document document;
        document.load(settings);
        const auto& entries = document.root()->nodes();
        if (entries.empty())
            return {};

        std::vector<RuleInput> inputs;
        for (const auto& entry: entries)
        {
            const auto filter = std::string(entry->getName());
            try
            {
                if (entry->type() != sptk::xdoc::Node::Type::Text || entry->getString().empty())
                    throw std::runtime_error("expected a schema file path");
                const auto schemaFile = config.parent_path() / entry->getString().c_str();
                sptk::Buffer schema;
                schema.loadFromFile(schemaFile);
                inputs.push_back({
                    filter,              ///< name: the filter speaks for the file policy
                    filter,
                    std::string(bytes(schema)),
                    "reject",
                    ""});
            }
            catch (const std::exception& error)
            {
                throw std::runtime_error("filter '" + filter + "': " + error.what());
            }
        }
        return inputs;
    }
    catch (const std::exception& error)
    {
        throw std::runtime_error(config.string() + ": " + error.what());
    }
}

std::unique_ptr<const PublishSchemaPolicies> PublishSchemaPolicies::load(const std::filesystem::path& brokerConfig)
{
    return fromInputs(readFileSchemaInputs(brokerConfig));
}

bool PublishSchemaPolicies::accepts(std::span<const std::string_view> topic, std::string_view payload) const
{
    return validate(topic, payload).accepted;
}

PublishSchemaPolicies::Decision PublishSchemaPolicies::validate(std::span<const std::string_view> topic, std::string_view payload) const
{
    Decision decision;
#ifdef XMQ_SPTK_JSON_SCHEMA
    for (const auto& rule: m_rules->policies)
    {
        if (!matches(rule->filter, topic))
            continue;
        rule->evaluated.fetch_add(1, std::memory_order_relaxed);
        if (!rule->schema || !rule->schema->validate(payload))
        {
            if (rule->action == Action::Redirect)
            {
                rule->redirected.fetch_add(1, std::memory_order_relaxed);
                decision.accepted = false;
                decision.rule = rule.get();
                decision.redirect = true;
                return decision;
            }
            if (rule->action == Action::Drop)
            {
                rule->dropped.fetch_add(1, std::memory_order_relaxed);
                decision.accepted = false;
                decision.rule = rule.get();
                decision.drop = true;
                return decision;
            }
            if (rule->action == Action::Disconnect)
            {
                rule->disconnected.fetch_add(1, std::memory_order_relaxed);
                decision.accepted = false;
                decision.rule = rule.get();
                decision.disconnect = true;
                return decision;
            }
            rule->rejected.fetch_add(1, std::memory_order_relaxed);
            decision.accepted = false;
            decision.rule = rule.get();
            return decision;
        }
    }
#else
    (void)topic;
    (void)payload;
#endif
    return decision;
}

std::vector<PublishSchemaPolicies::RuleStat> PublishSchemaPolicies::stats() const
{
    std::vector<RuleStat> list;
#ifdef XMQ_SPTK_JSON_SCHEMA
    for (const auto& rule: m_rules->policies)
    {
        RuleStat stat;
        stat.name = rule->name;
        stat.filter = rule->filterText;
        stat.action = rule->action;
        stat.redirectTopic = rule->redirectTopic;
        stat.evaluated = rule->evaluated.load(std::memory_order_relaxed);
        stat.rejected = rule->rejected.load(std::memory_order_relaxed);
        stat.redirected = rule->redirected.load(std::memory_order_relaxed);
        stat.dropped = rule->dropped.load(std::memory_order_relaxed);
        stat.disconnected = rule->disconnected.load(std::memory_order_relaxed);
        list.push_back(std::move(stat));
    }
#endif
    return list;
}

} // namespace xmq
