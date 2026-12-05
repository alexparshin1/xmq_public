/**
 * The screen a run passes through before it starts.
 *
 * Two things a run cannot discover for itself are asked for here: which interface the load
 * generator binds its source addresses to, and whether the broker is restarted between scenarios.
 * Both have defaults, and both defaults have been wrong in ways that cost a run: the interface is
 * a name that changes when a cable moves to the other port of the same machine, and a run that
 * does not restart the broker is not the same instrument as one that does.
 *
 * The screen refuses to start while something is wrong, and says what: an interface without a
 * carrier, fewer source addresses than the run needs, or a broker host that cannot be reached
 * without a password nobody typed.
 */
#pragma once

#include "frame.h"
#include "run_file.h"
#include "tui.h"

namespace stand {

/**
 * @brief Ask for the broker, its version, the interface, the addresses and the restart policy;
 *        true to start.
 *
 * Values edited here go back into @p spec, so the run that starts is the one the screen showed.
 * Esc or [Cancel] closes without starting; [Ok] starts when nothing is refused.
 *
 * @param shared A terminal the caller already owns, or null to open one.
 * @param canvas A frame the caller has already drawn its screen into, or null to clear the screen
 *               first. Passing the screen the dialog was opened from leaves it visible behind.
 */
bool confirmRunSetup(RunSpec& spec, tui::Terminal* shared = nullptr, tui::Frame* canvas = nullptr);

/// @brief Interfaces that have a carrier and are not loopback, bridge or wireless.
std::vector<std::string> clientInterfaces();

/// @brief How many of the addresses the run will bind are already on @p nic.
///
/// Counts the range the run uses - @p first octet and @p count of them - and not every address in
/// the subnet: the machine's own address is in the same subnet and is not one of the source
/// addresses, so counting the subnet made the screen say one more than the run would bind.
size_t boundAddressCount(const std::string& nic, const std::string& subnet, int first, int count);

/// @brief Whether the broker host answers ssh without a password.
bool sshReachable(const std::string& server);

/// @brief The password the screen keeps for this process only, or empty.
std::string& setupPassword();

/// @brief Remove the addresses this process added, if any are still there.
///
/// Registered at exit the first time the screen adds addresses: they are the stand's state, put
/// there for one run, and a machine left carrying them is a machine whose next run starts from a
/// different place than this one did.
void removeCreatedAddresses();

} // namespace stand
