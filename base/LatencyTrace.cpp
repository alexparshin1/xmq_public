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

#include "LatencyTrace.h"
#include "MessageProperties.h"

#include <sptk5/Printer.h>

#include <algorithm>
#include <array>
#include <format>
#include <utility>

using namespace std;
using namespace sptk;
using namespace xmq;

/// @brief Position of the stretch between two stamps in LatencySegments, or LatencySegmentCount.
static size_t segmentIndex(const LatencyPhase from, const LatencyPhase to)
{
    for (size_t i = 0; i < LatencySegmentCount; i++)
    {
        if (LatencySegments[i].m_from == from && LatencySegments[i].m_to == to)
        {
            return i;
        }
    }
    return LatencySegmentCount;
}

LatencyTraceTotal::LatencyTraceTotal(const LatencyTraceTotal& other)
    : m_count(other.m_count)
    , m_rejectedCount(other.m_rejectedCount)
    , m_segmentSum(other.m_segmentSum)
    , m_segmentCount(other.m_segmentCount)
    , m_phaseCount(other.m_phaseCount)
{
}

LatencyTraceTotal::LatencyTraceTotal(LatencyTraceTotal&& other) noexcept
{
    *this = std::move(other);
}

LatencyTraceTotal& LatencyTraceTotal::operator=(const LatencyTraceTotal& other)
{
    if (this != &other)
    {
        const std::scoped_lock lock(m_mutex, other.m_mutex);
        m_count = other.m_count;
        m_rejectedCount = other.m_rejectedCount;
        m_segmentSum = other.m_segmentSum;
        m_segmentCount = other.m_segmentCount;
        m_phaseCount = other.m_phaseCount;
    }
    return *this;
}

LatencyTraceTotal& LatencyTraceTotal::operator=(LatencyTraceTotal&& other) noexcept
{
    if (this != &other)
    {
        const std::scoped_lock lock(m_mutex, other.m_mutex);
        m_count = other.m_count;
        m_rejectedCount = other.m_rejectedCount;
        m_segmentSum = std::move(other.m_segmentSum);
        m_segmentCount = std::move(other.m_segmentCount);
        m_phaseCount = std::move(other.m_phaseCount);
    }
    return *this;
}

void LatencyTraceTotal::clear()
{
    const std::scoped_lock lock(m_mutex);
    m_count = 0;
    m_rejectedCount = 0;
    m_segmentSum = {};
    m_segmentCount = {};
    m_phaseCount = {};
}

void LatencyTraceTotal::add(const LatencyTrace* latency)
{
    const std::scoped_lock lock(m_mutex);

    // Reject the whole sample if its set (nonzero) phases aren't monotonically non-decreasing
    // within a clock domain - see the class-level comment on add() for why the check stops at
    // each domain boundary, and why a valid trace can still fail it.
    static constexpr std::array<std::pair<LatencyPhase, LatencyPhase>, 3> clockDomains {{
        {LatencyPhase::ClientSend, LatencyPhase::ClientWireOut},   // publisher's clock
        {LatencyPhase::ServerEventReady, LatencyPhase::ServerWireOut}, // broker's clock
        {LatencyPhase::ClientWireIn, LatencyPhase::ClientReceive}  // subscriber's clock
    }};

    for (const auto& [firstPhase, lastPhase]: clockDomains)
    {
        uint64_t previousTimestamp = 0;
        for (int i = static_cast<uint8_t>(firstPhase); i <= static_cast<uint8_t>(lastPhase); i++)
        {
            const auto timestamp = latency->m_trace[i];
            if (timestamp == 0)
            {
                continue;
            }
            if (timestamp < previousTimestamp)
            {
                ++m_rejectedCount;
                return;
            }
            previousTimestamp = timestamp;
        }
    }

    ++m_count;
    for (uint32_t i = 0; i < LatencyPhaseItemCount; i++)
    {
        if (latency->m_trace[i] != 0)
        {
            ++m_phaseCount[i];
        }
    }

    // Per stretch and not per phase: a stretch is accumulated only where both of its ends were
    // stamped, so a trace that lost a stamp somewhere costs that one figure its sample instead of
    // adding an epoch-sized error to it. A stretch that runs backwards was stamped across a clock
    // domain that disagrees, or re-stamped by a resend; it is left out too, and its absence is
    // visible in the sample count print() reports for that row.
    for (size_t i = 0; i < LatencySegmentCount; i++)
    {
        const auto from = latency->get(LatencySegments[i].m_from);
        const auto to = latency->get(LatencySegments[i].m_to);
        if (from == 0 || to < from)
        {
            continue;
        }
        m_segmentSum[i] += to - from;
        ++m_segmentCount[i];
    }
}

uint64_t LatencyTraceTotal::diff(const LatencyPhase from, const LatencyPhase to) const
{
    const auto index = segmentIndex(from, to);
    if (index >= LatencySegmentCount)
    {
        return 0;
    }

    const std::scoped_lock lock(m_mutex);
    const auto count = m_segmentCount[index];
    return count == 0 ? 0 : m_segmentSum[index] / count;
}

size_t LatencyTraceTotal::phaseCount(const LatencyPhase phase) const
{
    const auto index = static_cast<uint8_t>(phase);
    const std::scoped_lock lock(m_mutex);
    return index < LatencyPhaseItemCount ? m_phaseCount[index] : 0;
}

void LatencyTraceTotal::print(const string& scenarioTitle) const
{
    using enum LatencyPhase;

    size_t                                    sampleCount;
    size_t                                    rejectedCount;
    size_t                                    readyCount;
    size_t                                    wireInCount;
    std::array<uint64_t, LatencySegmentCount> averages;
    std::array<uint64_t, LatencySegmentCount> counts;
    {
        const scoped_lock lock(m_mutex);
        sampleCount = m_count;
        rejectedCount = m_rejectedCount;
        readyCount = m_phaseCount[static_cast<uint8_t>(ServerEventReady)];
        wireInCount = m_phaseCount[static_cast<uint8_t>(ServerWireIn)];
        for (size_t i = 0; i < LatencySegmentCount; i++)
        {
            counts[i] = m_segmentCount[i];
            averages[i] = counts[i] == 0 ? 0 : m_segmentSum[i] / counts[i];
        }
    }

    // Not "Scenario: ..." on purpose: the scenario-set reader starts a new measurements block at
    // every line with that prefix, so a heading here would discard the interval table printed
    // above it and the run would be recorded as having no result.
    COUT("Message path latency breakdown: " << scenarioTitle << ", " << sampleCount << " samples, "
                       << rejectedCount << " rejected as non-monotonic");
    if (sampleCount == 0)
    {
        COUT("");
        return;
    }

    COUT(std::format("{:<45} {:>10} {:>10} {:>10}", "Phase", "Latency, us", "Samples", "Clock"));
#ifdef _WIN32
    COUT("------------------------------------------------------------------------------");
#else
    COUT("──────────────────────────────────────────────────────────────────────────────");
#endif

    // A stretch whose ends belong to two processes is only a measurement while the two clocks
    // agree to better than the wait. When most samples ran backwards it is the clocks that ran
    // backwards, and the few that survived are the tail of a distribution that the offset has
    // eaten: printing their average as a wait would invent a figure, so the row says what it is.
    const auto clockDisagrees = [sampleCount](const size_t index, const uint64_t count)
    {
        return !LatencySegments[index].m_sameHost && count * 2 < sampleCount;
    };

    for (size_t i = 0; i < LatencySegmentCount; i++)
    {
        const auto& segment = LatencySegments[i];
        const auto& clock = segment.m_sameHost ? "same host" : "two hosts";
        if (counts[i] == 0)
        {
            COUT(std::format("{:<45} {:>10}", segment.m_label, "n/a"));
            continue;
        }
        if (clockDisagrees(i, counts[i]))
        {
            COUT(std::format("{:<45} {:>15}", segment.m_label, "clock skew"));
            continue;
        }
        COUT(std::format("{:<45} {:>10} {:>10} {:>10}", segment.m_label, averages[i], counts[i], clock));
    }

    // The stretch no process can stamp: everything left of the round trip once the three parts
    // measurable inside a single process are taken out - two wire crossings and the two wake-ups
    // that follow them. It is derived from stretches that never compare two clocks, so a clock
    // offset does not enter, and it is the one figure that says how much of the round trip the
    // sender, the broker and the receiver are not sitting in.
    const auto totalIndex = segmentIndex(ClientSend, ClientReceive);
    const auto clientSendIndex = segmentIndex(ClientSend, ClientWireOut);
    const auto serverIndex = segmentIndex(ServerEventReady, ServerWireOut);
    // The receiving side is three stamps and two waits after the wake-up, not one stretch between
    // its ends: ClientWireIn to ClientReceive has no row of its own.
    const std::array<size_t, 3> clientReceiveIndexes {
        segmentIndex(ClientWireIn, ClientBeforeDecode),
        segmentIndex(ClientBeforeDecode, ClientDecode),
        segmentIndex(ClientDecode, ClientReceive),
    };
    const auto allPresent = [&]
    {
        return totalIndex < LatencySegmentCount && clientSendIndex < LatencySegmentCount &&
               serverIndex < LatencySegmentCount &&
               std::all_of(clientReceiveIndexes.begin(), clientReceiveIndexes.end(),
                           [](const size_t index) { return index < LatencySegmentCount; });
    };
    if (allPresent())
    {
        auto samples = std::min({counts[totalIndex], counts[clientSendIndex], counts[serverIndex]});
        auto measured = averages[clientSendIndex] + averages[serverIndex];
        for (const auto index: clientReceiveIndexes)
        {
            samples = std::min(samples, counts[index]);
            measured += averages[index];
        }
        if (samples != 0 && averages[totalIndex] > measured)
        {
            COUT(std::format("{:<45} {:>10} {:>10} {:>10}", "Unattributed (wire and wake-ups)",
                             averages[totalIndex] - measured, samples, "derived"));
        }
    }

    if (wireInCount != 0 && readyCount == 0)
    {
        COUT("n/a: the broker stamps when the reactor woke a session only if it was started with XMQ_LATENCY_TRACE set.");
    }
    COUT("Samples: each row is averaged over the samples that carried both of its stamps.");
    COUT("Clock: a 'two hosts' row carries the difference between those hosts' clocks as well as the wait;");
    COUT("       'clock skew' means the difference is larger than the wait, so the row measures neither.");
    COUT("Unattributed: the round trip less the three stretches measured inside one process each.");
    COUT("");
}

void Latency::SNAP_LATENCY(const std::shared_ptr<IMessageProperties>& messageProperties, LatencyPhase phase, LatencyTraceTotal* latencyTraceTotal)
{
    if (messageProperties)
    {
        // Update the trace only if the message originator created it: auto-creating one here
        // would inject a binary user property into messages of clients that never opted in,
        // breaking MQTT 5 clients that enforce UTF-8 validity of user properties.
        if (auto* latencyTrace = messageProperties->getLatencyTrace())
        {
            latencyTrace->snap(phase);
            if (latencyTraceTotal)
            {
                latencyTraceTotal->add(latencyTrace);
            }
        }
    }
}

void Latency::SET_LATENCY(const std::shared_ptr<IMessageProperties>& messageProperties, LatencyPhase phase, const uint64_t valueMcs)
{
    if (messageProperties)
    {
        if (auto* latencyTrace = messageProperties->getLatencyTrace())
        {
            latencyTrace->set(phase, valueMcs);
        }
    }
}

void Latency::COPY_LATENCY(const std::shared_ptr<IMessageProperties>& srcMessageProperties, const std::shared_ptr<IMessageProperties>& dstMessageProperties)
{
    if (srcMessageProperties)
    {
        if (const auto* latencyTrace = srcMessageProperties->getLatencyTrace())
        {
            dstMessageProperties->setLatencyTrace(latencyTrace);
        }
    }
}
