/*
 * Where the scenario engine writes its progress output.
 *
 * xmq_scn leaves it at std::cout. xmq_runner points it at the run's log while a managed run is in
 * progress, so the engine's INTERVAL and summary lines cannot overwrite the terminal screen that
 * is drawing the same intervals from the typed callback.
 */
#pragma once

#include <sptk5/Printer.h>

#include <functional>
#include <iostream>
#include <ostream>

namespace xmq::scn {

/// Non-owning, as a reference: the stream outlives the setting and is never this code's to free.
inline std::reference_wrapper<std::ostream> scenarioOutput = std::ref(std::cout);

} // namespace xmq::scn

// Same locking and newline behaviour as the library's COUT, with a redirectable destination.
#undef COUT
#define COUT(a)                                                                                   \
    do                                                                                            \
    {                                                                                             \
        const std::scoped_lock printLock(sptk::Console::printMutex());                            \
        xmq::scn::scenarioOutput.get() << a << "\n" << std::flush;                                \
    } while (false)
