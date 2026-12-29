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

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace sptk { class JavaScriptEngine; }

namespace xmq {

/**
 * @brief Managed payload transformation policies for one broker node.
 *
 * Immutable after load except for the per-rule counters and the sandboxed JavaScript engine each
 * rule owns (serialised by its mutex, since the engine is single-threaded). Policies are compiled
 * once at load: the script is the body of an ECMAScript function (ES5.1 with Duktape's partial
 * ES2015 extensions) with parameters `payload` and `topic`; it returns the new payload string.
 * Matching policies run in creation order and each receives the previous rule's output.
 */
class PublishTransformations
{
public:
    struct RuleInput
    {
        std::string name;
        std::string topicFilter;
        std::string script;
    };

    struct Rule
    {
        std::string                              name;
        std::string                              filterText;
        std::vector<std::string>                 filter;
        std::unique_ptr<sptk::JavaScriptEngine>  engine;
        mutable std::mutex                       mutex;
        std::atomic<uint64_t>                    evaluated {0};
        std::atomic<uint64_t>                    transformed {0};
        std::atomic<uint64_t>                    failed {0};
    };

    struct Decision
    {
        bool         accepted {true};
        bool         matched {false};
        const Rule*  rule {nullptr}; ///< failing rule when !accepted
        std::string  error;
        std::string  payload;        ///< transformed payload when matched and accepted
    };

    struct RuleStat
    {
        std::string name;
        std::string filter;
        uint64_t    evaluated {0};
        uint64_t    transformed {0};
        uint64_t    failed {0};
    };

    /// Compiles managed policies into the immutable snapshot. Throws on an invalid filter or a
    /// script that does not compile, naming the policy.
    static std::unique_ptr<const PublishTransformations> fromInputs(const std::vector<RuleInput>& inputs);

    ~PublishTransformations();

    /**
     * @brief Applies all matching policies in creation order.
     * @param topicPath  Topic levels (as Topic::path()).
     * @param topicName  Full topic name, passed to the script as `topic`.
     * @param payload    Original payload bytes.
     */
    [[nodiscard]] Decision transform(std::span<const std::string_view> topicPath,
                                     std::string_view topicName,
                                     std::string_view payload) const;

    [[nodiscard]] std::vector<RuleStat> stats() const;

    [[nodiscard]] bool empty() const;

private:
    explicit PublishTransformations(std::vector<std::unique_ptr<Rule>> rules);

    std::vector<std::unique_ptr<Rule>> m_rules;
};

} // namespace xmq
