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
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace sptk::xdoc { class JsonSchema; }

namespace xmq {

/**
 * The ingress JSON Schema policies for one broker node. Immutable after load; the counters on
 * each rule are the only values that change between reads. Managed policies (from the
 * configuration database, see SchemaPolicyStore) and legacy file policies
 * (xmq_publish_schemas.json) are both loaded through the same fromInputs() path.
 */
class PublishSchemaPolicies
{
public:
    enum class Action
    {
        Reject = 0,
        Redirect = 1,
        Drop = 2,
        Disconnect = 3
    };

    struct RuleInput
    {
        std::string name;
        std::string topicFilter;   ///< MQTT topic filter; must not contain $share/ or wildcards in the wrong place
        std::string schemaJson;    ///< JSON Schema Draft 2020-12, validated when loaded
        std::string action;        ///< "reject" (default), "redirect", "drop" or "disconnect"
        std::string redirectTopic; ///< required when action is "redirect"
        std::string userProperties; ///< newline-separated key=value pairs, only with "redirect"
    };

    struct Rule
    {
        std::string                        name;
        std::string                        filterText;
        std::vector<std::string>           filter;
        std::shared_ptr<sptk::xdoc::JsonSchema> schema;
        Action                             action {Action::Reject};
        std::string                        redirectTopic;
        std::vector<std::pair<std::string, std::string>> userProperties;
        std::atomic<uint64_t>              evaluated {0};
        std::atomic<uint64_t>              rejected {0};
        std::atomic<uint64_t>              redirected {0};
        std::atomic<uint64_t>              dropped {0};
        std::atomic<uint64_t>              disconnected {0};
    };

    struct Decision
    {
        bool accepted = true;
        const Rule* rule = nullptr; ///< rule that refused or redirected, when not accepted
        bool redirect = false;      ///< redirect the payload instead of rejecting the publish
        bool drop = false;          ///< accept and discard the payload, delivering it nowhere
        bool disconnect = false;    ///< disconnect the publishing client
    };

    struct RuleStat
    {
        std::string name;
        std::string filter;
        Action      action {Action::Reject};
        std::string redirectTopic;
        uint64_t    evaluated {0};
        uint64_t    rejected {0};
        uint64_t    redirected {0};
        uint64_t    dropped {0};
        uint64_t    disconnected {0};
    };

    /** Reads the legacy file's entries (filter -> schema text) for import into a store. */
    static std::vector<RuleInput> readFileSchemaInputs(const std::filesystem::path& brokerConfig);

    /** Loads the legacy file-based policies (xmq_publish_schemas.json beside the broker config). */
    static std::unique_ptr<const PublishSchemaPolicies> load(const std::filesystem::path& brokerConfig);

    /** Compiles managed policies (or a file's entries converted to inputs) into the immutable list. */
    static std::unique_ptr<const PublishSchemaPolicies> fromInputs(const std::vector<RuleInput>& inputs);

    ~PublishSchemaPolicies();

    /** True when every matching rule accepts the payload. Kept for compatibility with the
     *  file-based callers; new code should call validate(). */
    [[nodiscard]] bool accepts(std::span<const std::string_view> topic, std::string_view payload) const;

    /** Evaluates every matching rule in load order; the first failing rule decides. */
    [[nodiscard]] Decision validate(std::span<const std::string_view> topic, std::string_view payload) const;

    /** Per-rule counters and configuration, in load order. Counters reset on every reload. */
    [[nodiscard]] std::vector<RuleStat> stats() const;

    /** Empty policies (bad/absent file or an empty store) yields a null result, never a valid accept-everything set. */
    [[nodiscard]] bool empty() const;

private:
    struct Rules;
    explicit PublishSchemaPolicies(std::unique_ptr<const Rules> rules);

    std::unique_ptr<const Rules> m_rules;
};

} // namespace xmq
