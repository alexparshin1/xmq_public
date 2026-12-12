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

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace xmq {

/**
 * @brief Which part of the broker's live state a count is asked about.
 */
enum class StateTarget
{
    Clients,        ///< Client sessions, connected and restored.
    Subscriptions,  ///< Client subscriptions: one record per client and filter.
    Topics          ///< Topic names the broker knows, excluding subscription filters.
};

/**
 * @brief One question about the live state, in the shape of a count-only SQL query.
 *
 * `SELECT COUNT(clients|subscriptions|topics) [WHERE condition [AND condition ...]]`. There is no
 * row-returning form and nothing to write: the answer is one number, which is what lets the query
 * run against live state under the locks the state already has, with no snapshot to build and no
 * page of rows to serialize.
 *
 * The parser is deliberately small and strict. Every refusal names the query, what it could not
 * read, and what is accepted instead, because the caller is usually a shell script whose only
 * diagnostic is the message. A write verb, a `SELECT *`, a field that does not belong to the
 * target, or a value of the wrong type is refused rather than ignored.
 *
 * Conditions are compared case-sensitively. `=` and `<>` compare text exactly, `LIKE` supports
 * `%` (any run, including none) and `_` (exactly one character) and has no escape character. A
 * `topic` criterion takes an MQTT filter and `=` counts a topic a subscriber to that filter would
 * receive, which is the reading an MQTT operator expects; `LIKE` is refused there because it would
 * silently mean something else. A `filter` criterion compares the subscription's own text, and
 * `filter = 'sensors/#'` counts the subscriptions that asked for exactly that, not the ones a
 * message on `sensors/1` would reach.
 *
 * A `listener` criterion accepts the key the broker uses internally (`tcp:1883`,
 * `unix:/run/xmq/xmq.sock`), its wording (`port 1883`, `socket /run/xmq/xmq.sock`) or the bare
 * port or path (`1883`, `/run/xmq/xmq.sock`), so neither form has to be guessed.
 */
class XMQ_EXPORT StateQuery final
{
public:
    /**
     * @brief A field a condition may test.
     */
    enum class Field
    {
        ClientId,
        Listener,
        Connected,
        CleanSession,
        QueueDepth,
        Filter,
        Topic
    };

    /**
     * @brief A comparison a condition may make.
     */
    enum class Operator
    {
        Equal,
        NotEqual,
        Less,
        LessOrEqual,
        Greater,
        GreaterOrEqual,
        Like
    };

    /**
     * @brief One condition of a query.
     */
    struct Condition
    {
        Field         m_field {Field::ClientId};
        Operator      m_operator {Operator::Equal};
        std::string   m_text;            ///< The value of a text field.
        std::int64_t  m_number {0};      ///< The value of queue_depth.
        bool          m_boolean {false}; ///< The value of connected and clean_session.
    };

    /**
     * @brief Parse a query.
     *
     * @param query             The text as the caller wrote it.
     * @return The query, with the target and the conditions in the order written.
     * @throws std::invalid_argument naming the query, what was refused, and what is accepted.
     */
    static StateQuery parse(std::string_view query);

    [[nodiscard]] StateTarget target() const
    {
        return m_target;
    }

    /**
     * @brief The target as `SELECT COUNT(...)` writes it: "clients", "subscriptions" or "topics".
     */
    [[nodiscard]] const char* targetName() const;

    [[nodiscard]] const std::vector<Condition>& conditions() const
    {
        return m_conditions;
    }

    /**
     * @brief Does a client session count?
     * @param clientId          The session's client id.
     * @param listenerKey       The key of the listener its connection arrived on, empty when it has none.
     * @param connected         Whether the session currently has a connection.
     * @param cleanSession      Whether the session is clean.
     * @param queueDepth        Messages waiting in the session's in-flight queue.
     */
    [[nodiscard]] bool matchesClient(std::string_view clientId, std::string_view listenerKey, bool connected,
                                     bool cleanSession, std::uint64_t queueDepth) const;

    /**
     * @brief Does one client subscription count?
     * @param filter            The filter the client asked for, as it was written.
     * @param clientId          The client holding the subscription.
     */
    [[nodiscard]] bool matchesSubscription(std::string_view filter, std::string_view clientId) const;

    /**
     * @brief Does a concrete topic name count?
     * @param topicName         The topic name, without wildcards.
     */
    [[nodiscard]] bool matchesTopic(std::string_view topicName) const;

private:
    friend class StateQueryParser;

    StateTarget             m_target {StateTarget::Clients};
    std::vector<Condition>  m_conditions;
};

} // namespace xmq
