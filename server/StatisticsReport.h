/*
╔══════════════════════════════════════════════════════════════════════════════╗
║                       XMQ Message QUEUE                                      ║
╟──────────────────────────────────────────────────────────────────────────────╢
║  copyright            © 1999-2026 by Alexey Parshin                          ║
║  email                alexeyp@gmail.com                                      ║
║  code review                                                                 ║
╟──────────────────────────────────────────────────────────────────────────────╢
║  This Source Code Form is subject to the terms of the Mozilla Public         ║
║  License, v. 2.0. If a copy of the MPL was not distributed with this         ║
║  file, You can obtain one at https://mozilla.org/MPL/2.0/.                   ║
╚══════════════════════════════════════════════════════════════════════════════╝
*/

#pragma once

#include <string>
#include <vector>

namespace xmq {

struct BrokerMetrics;

/**
 * @brief The broker's counters as a few lines of text, for a log.
 *
 * The same figures the dashboard, Prometheus and $SYS show, written out for the one reader they
 * cannot serve: someone looking at the log after the fact. `xmq_signal statistics` sends SIGUSR1,
 * the service loop calls this and logs every line, and the numbers land beside the events they
 * explain - a drop, a reconnect, a queue that stood full at 03:14.
 *
 * One line per subject rather than one long line, because a log reader greps for a subject: a
 * line that answers "clients" is found by more people than a line that answers everything.
 *
 * @param metrics   Counters of the running broker.
 * @return the lines, each starting with "Statistics: ".
 */
std::vector<std::string> statisticsReport(const BrokerMetrics& metrics);

} // namespace xmq
