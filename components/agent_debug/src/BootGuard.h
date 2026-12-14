/**
 * \file BootGuard.h
 * \brief Crash-loop escape: main loop entry and the DBG BOOTFAIL test command.
 *
 * bootGuardStart() is declared in agent_debug/AgentDebug.h.
 */

#pragma once

namespace cdc::agent_debug {

/**
 * \brief Marks the boot as good on the first main loop pass or lockdown entry
 *        and disarms the boot deadline, or provokes the failure armed by
 *        DBG BOOTFAIL.
 */
void bootGuardMainLoop();

void cmdDbgBootFail(const char* args);

}  // namespace cdc::agent_debug
