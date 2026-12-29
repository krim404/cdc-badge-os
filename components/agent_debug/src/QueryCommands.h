/**
 * \file QueryCommands.h
 * \brief DBG subcommands for BLE, secure element, USB and plugin state.
 */

#pragma once

namespace cdc::agent_debug {

void cmdDbgBle(const char* args);
void cmdDbgSe(const char* args);
void cmdDbgUsb(const char* args);
void cmdDbgPlugins(const char* args);
void cmdDbgTrigger(const char* args);
void cmdDbgNet(const char* args);
void cmdDbgToasts(const char* args);
void cmdDbgEpd(const char* args);
void cmdDbgPads(const char* args);

}  // namespace cdc::agent_debug
