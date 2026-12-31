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

#include "Scenario.h"

#ifndef _WIN32
#include <csignal>
#endif

using namespace std;
using namespace sptk;
using namespace xmq;

int main(const int argc, const char* argv[])
{
    const vector<string> args(argv, argv + argc);
#ifndef _WIN32
    // A TLS or TCP peer closing while a worker still writes must surface as a write error in
    // the scenario, not kill the whole xmq_scn process with SIGPIPE.
    signal(SIGPIPE, SIG_IGN);
#endif
    try
    {
        Scenario scenario(args);
        return scenario.run();
    }
    catch (const Exception& e)
    {
        CERR(e.message());
    }
    return 1;
}
