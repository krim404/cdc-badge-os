/**
 * \file AgentTask.h
 * \brief Task dbg_watch: plays DBG KEYS sequences and reports a stalled main
 *        loop.
 */

#pragma once

#include <cstdint>

namespace cdc::agent_debug {

/** \brief Starts the task dbg_watch; called once from the main task at boot. */
void startAgentTask();

/** \brief Number of DBG KEYS steps not yet started; 0 while no sequence plays. */
uint8_t keySequenceRemaining();

void cmdDbgKeys(const char* args);

}  // namespace cdc::agent_debug
