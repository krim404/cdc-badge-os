---
title: "ADR-0024: Plugin commands return a framed reply"
description: plugin_on_cmd returns text through host_cmd_reply and a result code the caller sees.
sidebar:
  order: 24
---

**Status**: accepted
**Date**: 2026-12-14
**Source**: `components/plugin_manager/include/plugin_manager/host_api.h` (`host_cmd_consume`, `host_cmd_reply`, `HOST_CMD_REPLY_MAX`); `components/plugin_manager/include/plugin_manager/CmdReply.h`; `components/plugin_manager/src/PluginSerialCommands.cpp`

## Context

`PLUGIN CMD <id> <args>` forwards a command string to a plugin. Host tools and tests need lists
and data back from the plugin, not only success or failure, and the reply must not be able to
inject control sequences into the console or break the line protocol.

## Decision

- The host fires the optional `plugin_on_cmd` export; the plugin pulls the command with
  `host_cmd_consume` and appends reply text with `host_cmd_reply`, both valid only inside
  `plugin_on_cmd`.
- The reply buffer (`CmdReply`, `HOST_CMD_REPLY_MAX = 4096` bytes) belongs to the caller and
  accepts text only from the plugin bound to it. Invalid UTF-8 and every control character other
  than TAB and LF become `?`; text beyond the cap is cut at a character boundary and marks the
  reply truncated.
- On the console every reply line is prefixed with `| `, followed by one status line: `OK`,
  `ERR handler <rc>`, `ERR trap` or `ERR no_handler`, with ` truncated` appended when cut. The
  return value of `plugin_on_cmd` is the result: `HOST_OK` is success, a negative `HOST_ERR_*`
  is reported. The reply is delivered in both cases.

## Consequences

- Enables: scripted access to plugin data and host-side tests through the shell.
- Must hold: reply text stays sanitized and framed; the status line is always the last line.
- Cost: replies are limited to 4096 bytes per dispatch.
