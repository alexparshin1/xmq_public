/*
╔══════════════════════════════════════════════════════════════════════════════╗
║                       XMQ Message Queue                                          ║
║  copyright            © 1999-2026 by Alexey Parshin                             ║
║  email                alexeyp@gmail.com                                          ║
╟──────────────────────────────────────────────────────────────────────────────╢
║  This Source Code Form is subject to the terms of the Mozilla Public         ║
║  License, v. 2.0. If a copy of the MPL was not distributed with this         ║
║  file, You can obtain one at https://mozilla.org/MPL/2.0/.                   ║
╚══════════════════════════════════════════════════════════════════════════════╝
*/

#include "ScenarioApi.h"

#include "ScenarioEngine.h"

#include <chrono>
#include <memory>
#include <string>
#include <vector>

namespace xmq {
namespace scn {

ScenarioRunner::ScenarioRunner(const std::string& filePath, const std::string& profile)
    : m_engine(std::make_unique<ScenarioEngine>())
{
    m_engine->load(filePath, profile);
}

ScenarioRunner::ScenarioRunner(CTestScenario scenario)
    : m_engine(std::make_unique<ScenarioEngine>(scenario))
{
}

void ScenarioRunner::scenario(CTestScenario scenario)
{
    m_engine->setScenario(std::move(scenario));
}

CTestScenario& ScenarioRunner::scenario()
{
    return m_engine->scenario();
}

void ScenarioRunner::intervalCallback(IntervalCallback callback)
{
    m_intervalCallback = std::move(callback);
    m_engine->intervalCallback(std::move(m_intervalCallback));
}

void ScenarioRunner::requestStop()
{
    m_engine->requestStop();
}

void ScenarioRunner::bindAddresses(sptk::Strings addresses)
{
    m_engine->bindAddresses(std::move(addresses));
}

void ScenarioRunner::sslKeys(std::shared_ptr<sptk::SSLKeys> sslKeys)
{
    m_engine->sslKeys(std::move(sslKeys));
}

void ScenarioRunner::warmup(std::chrono::seconds duration)
{
    m_engine->warmup(duration);
}

void ScenarioRunner::logEngine(std::shared_ptr<sptk::LogEngine> logEngine)
{
    m_engine->logEngine(std::move(logEngine));
}

void ScenarioRunner::connectIntervals(const size_t count)
{
    m_engine->connectIntervals(count);
}

void ScenarioRunner::resultInterval(const std::chrono::microseconds interval)
{
    m_engine->reportInterval(interval);
}

void ScenarioRunner::commandProperties(std::shared_ptr<MessageProperties> connectProperties,
                                       std::shared_ptr<MessageProperties> publishProperties)
{
    m_engine->commandProperties(std::move(connectProperties), std::move(publishProperties));
}

void ScenarioRunner::subscriptionRate(size_t value)
{
    m_engine->subscriptionRate(value);
}

void ScenarioRunner::subscriptionTimeout(std::chrono::seconds value)
{
    m_engine->subscriptionTimeout(value);
}

void ScenarioRunner::ackWindow(size_t value)
{
    m_engine->ackWindow(value);
}

void ScenarioRunner::autoAckWindow()
{
    m_engine->autoAckWindow();
}

bool ScenarioRunner::warmingUp() const
{
    return m_engine && m_engine->warmingUp();
}

bool ScenarioRunner::measuring() const
{
    return m_engine && m_engine->measuring();
}

size_t ScenarioRunner::ackWindowLimit() const
{
    return m_engine ? m_engine->ackWindowLimit() : 0;
}

void ScenarioRunner::connectDelay(std::chrono::microseconds delay)
{
    m_engine->connectDelay(delay);
}

void ScenarioRunner::runOutput(const bool enable)
{
    m_engine->runnerOutput(enable);
}

void ScenarioRunner::showProgress(const bool show)
{
    m_engine->showProgress(show);
}

std::string ScenarioRunner::name() const
{
    return m_engine->name();
}

const std::string& ScenarioRunner::topicNamespace() const
{
    return m_engine->topicNamespace();
}

std::string ScenarioRunner::type() const
{
    return m_engine->type();
}

std::optional<RoundTripLatency::Totals> ScenarioRunner::summary() const
{
    return m_engine ? m_engine->runSummary() : std::nullopt;
}

void ScenarioRunner::enableTopicNamespace()
{
    m_engine->enableTopicNamespace();
}

int ScenarioRunner::run()
{
    std::vector<RoundTripLatency> clientPublishLatencies;
    const auto scenarioTitle = m_engine->name() + " [" + m_engine->topicNamespace() + "]";
    m_engine->connectClients(clientPublishLatencies, scenarioTitle);
    if (!m_engine->stopRequested() &&
        ScenarioEngine::typeFromString(m_engine->type()) != ScenarioEngine::Type::Connections &&
        ScenarioEngine::typeFromString(m_engine->type()) != ScenarioEngine::Type::Subscriptions)
    {
        m_engine->publish(clientPublishLatencies, scenarioTitle);
    }
    return 0;
}

void ScenarioRunner::connectClients(std::vector<RoundTripLatency>& clientPublishLatencies, const std::string& scenarioTitle)
{
    m_engine->connectClients(clientPublishLatencies, scenarioTitle);
}

void ScenarioRunner::publish(std::vector<RoundTripLatency>& clientPublishLatencies, const std::string& scenarioTitle)
{
    m_engine->publish(clientPublishLatencies, scenarioTitle);
}

void ScenarioRunner::disconnectClients()
{
    m_engine->disconnectClients();
}

void ScenarioRunner::stop()
{
    requestStop();
}

} // namespace scn
} // namespace xmq
