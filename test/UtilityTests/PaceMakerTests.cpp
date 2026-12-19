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

#include "common/PaceMaker.h"

#include <gtest/gtest.h>
#include <thread>

using namespace std;
using namespace std::chrono;
using namespace xmq;

// A caller that stalls must not be handed the missed slots back-to-back: the catch-up is paid
// over the following intervals at a capped rate, and the missed wait is still visible to the
// coordinated-omission accounting.
TEST(PaceMakerTests, StallIsCaughtUpAtCappedRate)
{
    // 50 ms between slots, so the 5% catch-up step is 2.5 ms and the re-base threshold (50 ms)
    // sits well above the OS sleep granularity - a 1 ms interval is finer than a Windows timer
    // tick, where every wake-up would re-base and the debt could never be paid back.
    PaceMaker paceMaker(20);

    microseconds late {0};
    ASSERT_TRUE(paceMaker.next(&late));
    EXPECT_LT(late.count(), 500);

    this_thread::sleep_for(200ms);
    ASSERT_TRUE(paceMaker.next(&late));
    EXPECT_GE(late.count(), 140000) << "The call after the stall must still report how late it is";
    EXPECT_GE(paceMaker.reBases(), 1U);
    const auto debtAfterStall = paceMaker.catchUpDebt();
    EXPECT_GT(debtAfterStall.count(), 0);

    const auto started = steady_clock::now();
    for (int i = 0; i < 20; ++i)
    {
        ASSERT_TRUE(paceMaker.next());
    }
    const auto elapsed = duration_cast<milliseconds>(steady_clock::now() - started);

    // During recovery each interval is shortened by at most 5% - 2.5 ms of the 50 ms - so twenty
    // slots take about 950 ms. An unbounded catch-up would fire them at once; a schedule that
    // never shortens would take the full second and leave the debt unpaid.
    EXPECT_GE(elapsed.count(), 500);
    EXPECT_LE(elapsed.count(), 3000);
    EXPECT_LT(paceMaker.catchUpDebt().count(), debtAfterStall.count());

    paceMaker.resetReBases();
    EXPECT_EQ(0U, paceMaker.reBases());
    EXPECT_EQ(0, paceMaker.catchUpDebt().count());
}
