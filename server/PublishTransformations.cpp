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

#include "PublishTransformations.h"

#include <sptk5/JavaScript.h>

#include <mutex>
#include <stdexcept>
#include <utility>

using namespace std;

namespace xmq {

namespace {

constexpr size_t scriptMemoryBytes = 2 * 1024 * 1024;
constexpr int    scriptTimeoutMs = 100;
constexpr size_t scriptMaxBytes = 64 * 1024;

vector<string> compileFilter(string_view filter)
{
    if (filter.empty() || filter.size() > 65535 || filter.find('\0') != filter.npos ||
        filter.starts_with("$share/"))
        throw runtime_error("expected an MQTT topic filter");

    vector<string> levels;
    for (;;)
    {
        const auto slash = filter.find('/');
        const auto level = filter.substr(0, slash);
        if (level.find_first_of("+#") != level.npos &&
            level != "+" && !(level == "#" && slash == filter.npos))
            throw runtime_error("invalid MQTT wildcard placement");
        levels.emplace_back(level);
        if (slash == filter.npos)
            return levels;
        filter.remove_prefix(slash + 1);
    }
}

bool matches(const vector<string>& filter, span<const string_view> topic)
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

} // namespace

PublishTransformations::PublishTransformations(vector<unique_ptr<Rule>> rules)
    : m_rules(std::move(rules))
{
}

PublishTransformations::~PublishTransformations() = default;

bool PublishTransformations::empty() const
{
    return m_rules.empty();
}

unique_ptr<const PublishTransformations> PublishTransformations::fromInputs(const vector<RuleInput>& inputs)
{
    if (inputs.empty())
        return nullptr;

    vector<unique_ptr<Rule>> rules;
    for (const auto& input: inputs)
    {
        if (input.name.empty())
            throw runtime_error("a transformation policy needs a name");
        try
        {
            auto rule = make_unique<Rule>();
            rule->name = input.name;
            rule->filterText = input.topicFilter;
            rule->filter = compileFilter(input.topicFilter);

            sptk::JavaScriptEngine::Limits limits;
            limits.maxMemoryBytes = scriptMemoryBytes;
            limits.timeout = chrono::milliseconds(scriptTimeoutMs);
            limits.maxScriptBytes = scriptMaxBytes;
            rule->engine = make_unique<sptk::JavaScriptEngine>(limits);
            string error;
            if (!rule->engine->defineFunction("payload, topic", input.script, error))
                throw runtime_error(error);
            rules.push_back(std::move(rule));
        }
        catch (const exception& error)
        {
            throw runtime_error("policy '" + input.name + "': " + error.what());
        }
    }
    return unique_ptr<const PublishTransformations>(new PublishTransformations(std::move(rules)));
}

PublishTransformations::Decision PublishTransformations::transform(const span<const string_view> topicPath,
                                                                  const string_view topicName,
                                                                  const string_view inputPayload) const
{
    Decision decision;
    string current;
    for (const auto& rule: m_rules)
    {
        if (!matches(rule->filter, topicPath))
            continue;
        if (!decision.matched)
        {
            decision.matched = true;
            current.assign(inputPayload);
        }
        rule->evaluated.fetch_add(1, memory_order_relaxed);
        string result;
        string error;
        bool ok = false;
        {
            const lock_guard lock(rule->mutex);
            ok = rule->engine->callFunction({current, topicName}, result, error);
        }
        if (!ok)
        {
            rule->failed.fetch_add(1, memory_order_relaxed);
            decision.accepted = false;
            decision.rule = rule.get();
            decision.error = std::move(error);
            return decision;
        }
        current = std::move(result);
        rule->transformed.fetch_add(1, memory_order_relaxed);
    }
    if (decision.matched)
        decision.payload = std::move(current);
    return decision;
}

vector<PublishTransformations::RuleStat> PublishTransformations::stats() const
{
    vector<RuleStat> list;
    for (const auto& rule: m_rules)
    {
        RuleStat stat;
        stat.name = rule->name;
        stat.filter = rule->filterText;
        stat.evaluated = rule->evaluated.load(memory_order_relaxed);
        stat.transformed = rule->transformed.load(memory_order_relaxed);
        stat.failed = rule->failed.load(memory_order_relaxed);
        list.push_back(std::move(stat));
    }
    return list;
}

} // namespace xmq
