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
    PaceMaker paceMaker(1000); // 1 ms between slots

    microseconds late {0};
    ASSERT_TRUE(paceMaker.next(&late));
    EXPECT_LT(late.count(), 500);

    this_thread::sleep_for(20ms);
    ASSERT_TRUE(paceMaker.next(&late));
    EXPECT_GE(late.count(), 15000) << "The call after the stall must still report how late it is";
    EXPECT_GE(paceMaker.reBases(), 1U);
    const auto debtAfterStall = paceMaker.catchUpDebt();
    EXPECT_GT(debtAfterStall.count(), 0);

    const auto started = steady_clock::now();
    for (int i = 0; i < 20; ++i)
    {
        ASSERT_TRUE(paceMaker.next());
    }
    const auto elapsed = duration_cast<microseconds>(steady_clock::now() - started);

    // During recovery each interval is shortened by at most 5%, so twenty slots take about
    // twenty intervals minus a twentieth of the debt each - tens of microseconds at this rate.
    // An unbounded catch-up would fire them at once (elapsed near zero); a schedule that never
    // shortens would take the full twenty milliseconds.
    EXPECT_GE(elapsed.count(), 1);
    EXPECT_LE(elapsed.count(), 20000);
    EXPECT_LT(paceMaker.catchUpDebt().count(), debtAfterStall.count());

    paceMaker.resetReBases();
    EXPECT_EQ(0U, paceMaker.reBases());
    EXPECT_EQ(0, paceMaker.catchUpDebt().count());
}
