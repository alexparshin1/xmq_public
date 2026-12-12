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

#include "StateQuery.h"
#include "ListenerKey.h"
#include "server/Subscription/RetainedMessages.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <stdexcept>
#include <string>

using namespace std;

namespace xmq {

namespace {

bool isWordCharacter(const char character)
{
    return isalnum(static_cast<unsigned char>(character)) != 0 || character == '_';
}

string upperCase(const string_view text)
{
    string result(text);
    for (auto& character: result)
    {
        character = static_cast<char>(toupper(static_cast<unsigned char>(character)));
    }
    return result;
}

/// SQL LIKE with % and _, no escape character: whichever shape the caller writes, it means the
/// same thing on every platform and cannot smuggle a pattern the query language did not define.
bool likeMatches(const string_view pattern, const string_view text)
{
    size_t patternPos = 0;
    size_t textPos = 0;
    auto   starPos = string_view::npos;
    auto   starResume = string_view::npos;
    while (textPos < text.size())
    {
        if (patternPos < pattern.size() && pattern[patternPos] == '%')
        {
            // Remember where a failed match may resume: after the star, at the next character of
            // the text. A later mismatch backtracks to it and lets the star swallow one more.
            starPos = patternPos++;
            starResume = textPos;
        }
        else if (patternPos < pattern.size() &&
                 (pattern[patternPos] == '_' || pattern[patternPos] == text[textPos]))
        {
            ++patternPos;
            ++textPos;
        }
        else if (starPos != string_view::npos)
        {
            patternPos = starPos + 1;
            textPos = ++starResume;
        }
        else
        {
            return false;
        }
    }

    while (patternPos < pattern.size() && pattern[patternPos] == '%')
    {
        ++patternPos;
    }
    return patternPos == pattern.size();
}

const char* targetNameOf(const StateTarget target)
{
    switch (target)
    {
    case StateTarget::Clients:
        return "clients";
    case StateTarget::Subscriptions:
        return "subscriptions";
    case StateTarget::Topics:
        return "topics";
    }
    return "unknown";
}

} // namespace

/**
 * @brief The parser for the count language.
 *
 * A hand-written scanner over the query text. It is small on purpose: the language has one verb, one
 * target and a list of conditions, and everything outside that shape is refused with the reason.
 * The text is kept as the caller wrote it, so a refusal can quote it back.
 */
class StateQueryParser final
{
public:
    explicit StateQueryParser(const string_view text)
        : m_text(text)
    {
    }

    StateQuery parse();

private:
    void        skipSpace();
    [[nodiscard]] bool atEnd() const
    {
        return m_pos >= m_text.size();
    }
    [[nodiscard]] string word();
    [[nodiscard]] string_view remainder() const
    {
        return m_text.substr(min(m_pos, m_text.size()));
    }
    [[nodiscard]] bool consumeKeyword(string_view keyword);
    void             expect(char character, const string& reason);
    [[nodiscard]] string   readString();
    [[nodiscard]] int64_t  readNumber();
    [[nodiscard]] bool     readBoolean();
    [[nodiscard]] StateQuery::Operator readOperator();
    [[nodiscard]] StateQuery::Condition readCondition();
    [[nodiscard]] StateQuery::Field     readField(const string& name) const;
    void                                validateOperator(StateQuery::Field field, StateQuery::Operator op) const;
    [[noreturn]] void                   fail(const string& reason) const;

    string_view             m_text;
    size_t                  m_pos {0};
    StateTarget             m_target {StateTarget::Clients};
};

void StateQueryParser::skipSpace()
{
    while (!atEnd() && isspace(static_cast<unsigned char>(m_text[m_pos])) != 0)
    {
        ++m_pos;
    }
}

string StateQueryParser::word()
{
    const auto start = m_pos;
    while (!atEnd() && isWordCharacter(m_text[m_pos]))
    {
        ++m_pos;
    }
    return string(m_text.substr(start, m_pos - start));
}

bool StateQueryParser::consumeKeyword(const string_view keyword)
{
    skipSpace();
    if (m_pos + keyword.size() > m_text.size())
    {
        return false;
    }
    if (upperCase(m_text.substr(m_pos, keyword.size())) != keyword)
    {
        return false;
    }
    // A keyword is a word: WHEREABOUTS is not WHERE followed by ABOUTS.
    if (m_pos + keyword.size() < m_text.size() && isWordCharacter(m_text[m_pos + keyword.size()]))
    {
        return false;
    }
    m_pos += keyword.size();
    return true;
}

void StateQueryParser::expect(const char character, const string& reason)
{
    skipSpace();
    if (atEnd() || m_text[m_pos] != character)
    {
        fail(reason);
    }
    ++m_pos;
}

string StateQueryParser::readString()
{
    skipSpace();
    if (atEnd() || m_text[m_pos] != '\'')
    {
        fail("a text value is quoted, e.g. client_id = 'sensor-1'; '" +
             (atEnd() ? string("the end of the query") : string(remainder())) + "' is not");
    }
    ++m_pos;

    string value;
    while (!atEnd())
    {
        if (m_text[m_pos] == '\'')
        {
            // Two quotes inside a quoted value are one quote, the way SQL spells it.
            if (m_pos + 1 < m_text.size() && m_text[m_pos + 1] == '\'')
            {
                value += '\'';
                m_pos += 2;
                continue;
            }
            ++m_pos;
            return value;
        }
        value += m_text[m_pos++];
    }
    fail("a quoted value is not closed: it starts with ' and has no closing quote");
}

int64_t StateQueryParser::readNumber()
{
    skipSpace();
    if (atEnd() || m_text[m_pos] == '\'')
    {
        fail("a number was expected, not a quoted value");
    }

    const auto start = m_pos;
    if (m_text[m_pos] == '-' || m_text[m_pos] == '+')
    {
        ++m_pos;
    }
    while (!atEnd() && isdigit(static_cast<unsigned char>(m_text[m_pos])) != 0)
    {
        ++m_pos;
    }
    const string number(m_text.substr(start, m_pos - start));
    if (number.empty() || number == "-" || number == "+")
    {
        fail("a number was expected, not '" + string(remainder()) + "'");
    }

    try
    {
        return stoll(number);
    }
    catch (const out_of_range&)
    {
        fail("the number " + number + " is out of range");
    }
    catch (const invalid_argument&)
    {
        fail("'" + number + "' is not a number");
    }
}

bool StateQueryParser::readBoolean()
{
    skipSpace();
    const auto value = word();
    if (upperCase(value) == "TRUE")
    {
        return true;
    }
    if (upperCase(value) == "FALSE")
    {
        return false;
    }
    fail("true or false was expected, not '" + (value.empty() ? string(remainder()) : value) + "'");
}

StateQuery::Operator StateQueryParser::readOperator()
{
    skipSpace();
    if (atEnd())
    {
        fail("a condition ends after its field; a comparison and a value are missing");
    }

    const auto start = m_pos;
    const auto character = m_text[m_pos];

    if (isWordCharacter(character))
    {
        const auto value = word();
        if (upperCase(value) == "LIKE")
        {
            return StateQuery::Operator::Like;
        }
        m_pos = start;
        fail("'" + value + "' is not a comparison; write =, <>, <, <=, >, >= or LIKE");
    }

    if (character == '=')
    {
        ++m_pos;
        return StateQuery::Operator::Equal;
    }
    if (character == '<')
    {
        ++m_pos;
        if (!atEnd() && m_text[m_pos] == '>')
        {
            ++m_pos;
            return StateQuery::Operator::NotEqual;
        }
        if (!atEnd() && m_text[m_pos] == '=')
        {
            ++m_pos;
            return StateQuery::Operator::LessOrEqual;
        }
        return StateQuery::Operator::Less;
    }
    if (character == '>')
    {
        ++m_pos;
        if (!atEnd() && m_text[m_pos] == '=')
        {
            ++m_pos;
            return StateQuery::Operator::GreaterOrEqual;
        }
        return StateQuery::Operator::Greater;
    }
    if (character == '!')
    {
        ++m_pos;
        if (!atEnd() && m_text[m_pos] == '=')
        {
            ++m_pos;
            return StateQuery::Operator::NotEqual;
        }
    }

    fail("'" + string(remainder()) + "' is not a comparison; write =, <>, <, <=, >, >= or LIKE");
}

StateQuery::Field StateQueryParser::readField(const string& name) const
{
    const auto upper = upperCase(name);
    switch (m_target)
    {
    case StateTarget::Clients:
        if (upper == "CLIENT_ID")
        {
            return StateQuery::Field::ClientId;
        }
        if (upper == "LISTENER")
        {
            return StateQuery::Field::Listener;
        }
        if (upper == "CONNECTED")
        {
            return StateQuery::Field::Connected;
        }
        if (upper == "CLEAN_SESSION")
        {
            return StateQuery::Field::CleanSession;
        }
        if (upper == "QUEUE_DEPTH")
        {
            return StateQuery::Field::QueueDepth;
        }
        fail("'" + name + "' is not a field of clients; the fields are client_id, listener, connected, "
             "clean_session and queue_depth");
    case StateTarget::Subscriptions:
        if (upper == "FILTER")
        {
            return StateQuery::Field::Filter;
        }
        if (upper == "CLIENT_ID")
        {
            return StateQuery::Field::ClientId;
        }
        fail("'" + name + "' is not a field of subscriptions; the fields are filter and client_id");
    case StateTarget::Topics:
        if (upper == "TOPIC")
        {
            return StateQuery::Field::Topic;
        }
        fail("'" + name + "' is not a field of topics; the field is topic");
    }

    fail("'" + name + "' is not a field of " + string(targetNameOf(m_target)));
}

void StateQueryParser::validateOperator(const StateQuery::Field field, const StateQuery::Operator op) const
{
    if (op == StateQuery::Operator::Like)
    {
        if (field == StateQuery::Field::Connected || field == StateQuery::Field::CleanSession)
        {
            fail("connected and clean_session take true or false and compare with = or <>; LIKE is not available");
        }
        if (field == StateQuery::Field::QueueDepth)
        {
            fail("queue_depth compares a number with =, <>, <, <=, > or >=; LIKE is not available");
        }
        if (field == StateQuery::Field::Topic)
        {
            fail("topic takes an MQTT filter and compares with = or <>; LIKE would mean a different thing");
        }
        return;
    }

    if (field == StateQuery::Field::Connected || field == StateQuery::Field::CleanSession)
    {
        if (op != StateQuery::Operator::Equal && op != StateQuery::Operator::NotEqual)
        {
            fail("connected and clean_session compare with = or <>");
        }
    }

    if (field == StateQuery::Field::Topic && op != StateQuery::Operator::Equal && op != StateQuery::Operator::NotEqual)
    {
        fail("topic compares an MQTT filter with = or <>");
    }
}

StateQuery::Condition StateQueryParser::readCondition()
{
    skipSpace();
    const auto name = word();
    if (name.empty())
    {
        fail("a condition starts with a field name, e.g. connected = true");
    }

    StateQuery::Condition condition;
    condition.m_field = readField(name);
    condition.m_operator = readOperator();
    validateOperator(condition.m_field, condition.m_operator);

    switch (condition.m_field)
    {
    case StateQuery::Field::QueueDepth:
        condition.m_number = readNumber();
        break;
    case StateQuery::Field::Connected:
    case StateQuery::Field::CleanSession:
        condition.m_boolean = readBoolean();
        break;
    default:
        condition.m_text = readString();
        break;
    }

    return condition;
}

StateQuery StateQueryParser::parse()
{
    skipSpace();
    if (atEnd())
    {
        fail("nothing was asked; write SELECT COUNT(clients)");
    }

    const auto verb = word();
    if (verb.empty())
    {
        fail("a state query starts with SELECT COUNT(...), not '" + string(remainder()) + "'");
    }
    const auto verbUpper = upperCase(verb);
    if (verbUpper == "INSERT" || verbUpper == "UPDATE" || verbUpper == "DELETE" || verbUpper == "REPLACE" ||
        verbUpper == "DROP" || verbUpper == "ALTER" || verbUpper == "CREATE" || verbUpper == "TRUNCATE")
    {
        fail("'" + verb + "' would change the broker's state; a state query is read-only and can only count");
    }
    if (verbUpper != "SELECT")
    {
        fail("a state query starts with SELECT COUNT(...); '" + verb + "' is not a verb it knows");
    }

    skipSpace();
    const auto countStart = m_pos;
    const auto countWord = word();
    if (upperCase(countWord) != "COUNT")
    {
        m_pos = countStart;
        fail("only a count can be read: write SELECT COUNT(clients), COUNT(subscriptions) or COUNT(topics), not SELECT " +
             string(remainder()));
    }

    expect('(', "COUNT is followed by a target in parentheses: COUNT(clients)");
    skipSpace();
    const auto targetName = word();
    if (upperCase(targetName) == "CLIENTS")
    {
        m_target = StateTarget::Clients;
    }
    else if (upperCase(targetName) == "SUBSCRIPTIONS")
    {
        m_target = StateTarget::Subscriptions;
    }
    else if (upperCase(targetName) == "TOPICS")
    {
        m_target = StateTarget::Topics;
    }
    else if (targetName.empty())
    {
        fail("COUNT() names no target; write clients, subscriptions or topics");
    }
    else
    {
        fail("'" + targetName + "' is not a count target; the targets are clients, subscriptions and topics");
    }

    expect(')', "the count target is not closed; write COUNT(clients), COUNT(subscriptions) or COUNT(topics)");

    StateQuery query;
    query.m_target = m_target;

    skipSpace();
    if (atEnd())
    {
        return query;
    }

    if (!consumeKeyword("WHERE"))
    {
        // A trailing semicolon is how the query is written in a script; it is not a clause, and
        // refusing it would be the sort of pedantry that makes a tool annoying to use.
        if (!atEnd() && m_text[m_pos] == ';')
        {
            ++m_pos;
            skipSpace();
        }
        if (!atEnd())
        {
            fail("unexpected '" + string(remainder()) + "' after the count; the only clause is WHERE");
        }
        return query;
    }

    while (true)
    {
        skipSpace();
        if (atEnd())
        {
            fail("WHERE is followed by a condition, e.g. WHERE connected = true");
        }
        query.m_conditions.push_back(readCondition());

        skipSpace();
        if (!consumeKeyword("AND"))
        {
            break;
        }
    }

    skipSpace();
    if (!atEnd() && m_text[m_pos] == ';')
    {
        ++m_pos;
        skipSpace();
    }
    if (!atEnd())
    {
        fail("unexpected '" + string(remainder()) + "' after the conditions; conditions are joined with AND");
    }

    return query;
}

void StateQueryParser::fail(const string& reason) const
{
    throw invalid_argument("State query '" + string(m_text) + "': " + reason + ".");
}

namespace {

bool textMatches(const StateQuery::Condition& condition, const string_view value)
{
    switch (condition.m_operator)
    {
    case StateQuery::Operator::Equal:
        return value == condition.m_text;
    case StateQuery::Operator::NotEqual:
        return value != condition.m_text;
    case StateQuery::Operator::Like:
        return likeMatches(condition.m_text, value);
    default:
        return false;
    }
}

/**
 * @brief Does a listener criterion accept a connection's listener?
 *
 * The key is what the broker knows; an operator writes either the same key or the wording a log
 * line uses, and for a listener with only one variable part also just that part: the port or the
 * socket path. All of those name the same listener, so all of them are accepted.
 */
bool listenerMatches(const StateQuery::Condition& condition, const string_view listenerKey)
{
    const string     key(listenerKey);
    array<string, 3> candidates {key, listenerKeyName(key), string()};

    if (const auto port = listenerKeyPort(key); port != 0)
    {
        candidates[2] = to_string(port);
    }
    else if (key.starts_with("unix:"))
    {
        candidates[2] = key.substr(5);
    }

    const bool matched = any_of(candidates.begin(), candidates.end(),
                                [&condition](const string& candidate) {
                                    return candidate == condition.m_text ||
                                           (condition.m_operator == StateQuery::Operator::Like &&
                                            likeMatches(condition.m_text, candidate));
                                });
    return condition.m_operator == StateQuery::Operator::NotEqual ? !matched : matched;
}

bool numberMatches(const StateQuery::Condition& condition, const int64_t value)
{
    switch (condition.m_operator)
    {
    case StateQuery::Operator::Equal:
        return value == condition.m_number;
    case StateQuery::Operator::NotEqual:
        return value != condition.m_number;
    case StateQuery::Operator::Less:
        return value < condition.m_number;
    case StateQuery::Operator::LessOrEqual:
        return value <= condition.m_number;
    case StateQuery::Operator::Greater:
        return value > condition.m_number;
    case StateQuery::Operator::GreaterOrEqual:
        return value >= condition.m_number;
    default:
        return false;
    }
}

bool booleanMatches(const StateQuery::Condition& condition, const bool value)
{
    return condition.m_operator == StateQuery::Operator::Equal ? value == condition.m_boolean
                                                               : value != condition.m_boolean;
}

} // namespace

const char* StateQuery::targetName() const
{
    switch (m_target)
    {
    case StateTarget::Clients:
        return "clients";
    case StateTarget::Subscriptions:
        return "subscriptions";
    case StateTarget::Topics:
        return "topics";
    }
    return "unknown";
}

bool StateQuery::matchesClient(const string_view clientId, const string_view listenerKey, const bool connected,
                               const bool cleanSession, const uint64_t queueDepth) const
{
    for (const auto& condition: m_conditions)
    {
        switch (condition.m_field)
        {
        case Field::ClientId:
            if (!textMatches(condition, clientId))
            {
                return false;
            }
            break;
        case Field::Listener:
            if (!listenerMatches(condition, listenerKey))
            {
                return false;
            }
            break;
        case Field::Connected:
            if (!booleanMatches(condition, connected))
            {
                return false;
            }
            break;
        case Field::CleanSession:
            if (!booleanMatches(condition, cleanSession))
            {
                return false;
            }
            break;
        case Field::QueueDepth:
            if (!numberMatches(condition, static_cast<int64_t>(queueDepth)))
            {
                return false;
            }
            break;
        default:
            return false;
        }
    }
    return true;
}

bool StateQuery::matchesSubscription(const string_view filter, const string_view clientId) const
{
    for (const auto& condition: m_conditions)
    {
        switch (condition.m_field)
        {
        case Field::Filter:
            if (!textMatches(condition, filter))
            {
                return false;
            }
            break;
        case Field::ClientId:
            if (!textMatches(condition, clientId))
            {
                return false;
            }
            break;
        default:
            return false;
        }
    }
    return true;
}

bool StateQuery::matchesTopic(const string_view topicName) const
{
    for (const auto& condition: m_conditions)
    {
        if (condition.m_field != Field::Topic)
        {
            return false;
        }

        // MQTT matching, not text: 'sensors/#' names a tree, and that is the reading an operator
        // writing a topic filter expects. '<>' is the same test with the answer inverted.
        const bool matched = RetainedMessages::matches(condition.m_text, topicName);
        if (condition.m_operator == Operator::NotEqual ? matched : !matched)
        {
            return false;
        }
    }
    return true;
}

StateQuery StateQuery::parse(const string_view query)
{
    return StateQueryParser(query).parse();
}

} // namespace xmq
