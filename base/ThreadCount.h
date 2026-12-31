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

#include <sptk5/String.h>

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <thread>

namespace xmq {

/**
 * @brief How many send threads to run when the configuration says "auto".
 *
 * Four, flat. The count used to be a logarithm of the physical core count, calibrated on a single
 * eight-core machine; the 2026-10-17 AWS campaign (c5n.4xlarge, 16 vCPU, 8 physical cores) showed
 * that the Point-To-Point over TLS at 100000 connections needs four on the send side to keep up
 * with the receive side, and that this is also what the eight-thread bench answers. Flat, because
 * the two machines agreed: the curve is flat either side of the optimum, and one thread too few
 * costs a few per cent while one too many was measured to cost everything - eight send threads on
 * eight cores collapsed a Fan-Out to eleven seconds of latency and dropped eight per cent of the
 * messages on 2026-09-11. Anyone the four does not suit writes the number instead, and the startup
 * log says what it chose.
 */
[[nodiscard]] inline size_t automaticThreadCount()
{
    return 4;
}

/**
 * @brief The thread count a configured value asks for: a number, or "auto", or 0 meaning auto.
 *
 * "auto" and 0 mean the same thing, because a setting that used to be a number should be able to
 * say "decide for me" without anyone having to remember which spelling this file wants.
 *
 * @param configured    The configured value, "auto" or a decimal number.
 */
[[nodiscard]] inline bool isAutomaticThreadCount(const sptk::String& configured)
{
    const auto text = sptk::String(configured).trim().toLowerCase();
    return text.empty() || text == "auto" || text == "0";
}

/**
 * @brief Receive threads for "auto": one per logical CPU core, at least eight.
 *
 * All of them are available to encrypted connections; unencrypted connections use only the first
 * half (unencryptedReceiveThreadCount). TLS decryption runs on the receive path, so encrypted
 * connections need more receive workers than plain TCP: on the eight-core bench the encrypted
 * Point-To-Point ran best with eight receive threads while plain TCP ran best with four. Running
 * one worker per logical core and restricting plaintext to half of them gives each path its own
 * best count from a single "auto" setting.
 *
 * Eight is the minimum because fewer cores - on a VM, or on a small host - must not shrink the
 * default below the four plaintext receive workers the bench showed to be the best point.
 * Measured at 20K msg/s with a 1000-pair QoS1 Point-To-Point probe:
 *
 *   3/4  original explicit   107.6 us CPU/msg, p50 812 us
 *   auto 4/6 (3 plaintext)   125.3 us CPU/msg, p50 568 us
 *   4/8  (4 plaintext)       125.6 us CPU/msg, p50 520 us
 *   6/12                    136.4 us CPU/msg, p50 548 us
 *   8/16                    147.7 us CPU/msg, p50 560 us
 *
 * Four send / eight receive was the best latency point at the same CPU as auto 4/6; raising
 * further only added CPU. A floor of eight receive workers gives a smaller machine or VM the
 * same 4-send / 8-receive default as an eight-core Linux host.
 */
[[nodiscard]] inline size_t automaticReceiveThreadCount()
{
    constexpr size_t maxThreads = 256;
    constexpr size_t minimumThreads = 8;
    const auto cores = std::thread::hardware_concurrency();
    return std::clamp<size_t>(std::max<size_t>(cores == 0 ? 1 : cores, minimumThreads), 1, maxThreads);
}

/**
 * @brief How many receive workers an unencrypted connection may use.
 *
 * Half of the configured receive workers, rounded down, and at least one. Encrypted connections
 * may use every receive worker.
 */
[[nodiscard]] inline size_t unencryptedReceiveThreadCount(const size_t receiveThreadCount)
{
    return std::max<size_t>(1, receiveThreadCount / 2);
}

[[nodiscard]] inline size_t resolveReceiveThreadCount(const sptk::String& configured)
{
    if (isAutomaticThreadCount(configured))
    {
        return automaticReceiveThreadCount();
    }
    return static_cast<size_t>(sptk::String(configured).trim().toInt());
}

/**
 * @brief Queue depth above which an idle session waiting to be sent is steered to a shorter worker.
 *
 * Read once from XMQ_SEND_STEER_THRESHOLD, default 10. Zero disables steering.
 */
[[nodiscard]] inline size_t sendSteerThreshold()
{
    static const size_t threshold = []
    {
        const char* text = std::getenv("XMQ_SEND_STEER_THRESHOLD");
        if (text == nullptr)
        {
            return size_t {10};
        }
        return static_cast<size_t>(std::strtoul(text, nullptr, 10));
    }();
    return threshold;
}

[[nodiscard]] inline size_t resolveThreadCount(const sptk::String& configured)
{
    if (isAutomaticThreadCount(configured))
    {
        return automaticThreadCount();
    }
    return static_cast<size_t>(sptk::String(configured).trim().toInt());
}

/**
 * @brief Delivery workers for "auto": four.
 *
 * Four since 2026-10-17, from two. Two was chosen when the send and receive counts were three and
 * four; with them at four and six the delivery stage became the one that held a Fan-Out back, and
 * four workers recovered it (1788us on the bench against FlashMQ's 1807us). Two was tried again on
 * the AWS instance before this default was accepted, and four won there too: 1972us against 2032us.
 * An explicit setting still overrides this.
 */
[[nodiscard]] inline size_t automaticDeliveryThreadCount()
{
    return 4;
}

[[nodiscard]] inline size_t resolveDeliveryThreadCount(const sptk::String& configured)
{
    if (isAutomaticThreadCount(configured))
    {
        return automaticDeliveryThreadCount();
    }
    return static_cast<size_t>(sptk::String(configured).trim().toInt());
}

} // namespace xmq
