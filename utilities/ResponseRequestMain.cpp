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

// The tool's entry point, kept apart from its logic: the class lives in the xmq_utils library so a
// test can drive a real exchange through it, and a main() beside it would then be in the library
// too - one definition per executable that links it, and a clash with the test runner's own.

#include "ResponseRequest.h"
#include <sptk5/cutils>

using namespace std;
using namespace sptk;

int main(const int argc, const char* argv[])
{
    const vector<string> args(argv, argv + argc);
    try
    {
        // Inside the try, not before it. The constructor reads the command line, and everything it
        // refuses - an unknown property, a number given a word, properties asked for on a protocol
        // version that has none - used to leave the process on an unhandled exception instead of a
        // message.
        xmq::ResponseRequest responseRequest(args);
        return responseRequest.run();
    }
    catch (const Exception& e)
    {
        CERR(e.message());
    }
    return 1;
}
