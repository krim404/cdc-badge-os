#pragma once

#include "ICommandRegistry.h"
#include <cstdint>

namespace cdc::serial {

class LineEditor;

/**
 * Callbacks for external notifications
 */
using TextChangeCallback = void (*)(const char* field, const char* value);
using TimeChangeCallback = void (*)();

/**
 * Serial Command Processor
 *
 * Main entry point for serial command handling. Handles:
 * - Input buffering and line editing
 * - Command dispatching via ICommandRegistry
 * - Optional authentication (FEATURE_SECURE_SERIAL)
 * - Special input modes (vCard, CSR, etc.)
 */
class SerialCmd {
public:
    static constexpr size_t CMD_BUFFER_SIZE = 256;
    static constexpr uint32_t AUTH_TIMEOUT_MS = 5 * 60 * 1000;  // 5 minutes

    /**
     * Initialize serial command system
     */
    static void init();

    /**
     * Process one character from input
     * Call this regularly from main loop
     * @return true if a complete command was executed
     */
    static bool process();

#if FEATURE_AGENT_DEBUG
    /**
     * Check whether every byte of the command line being executed came from
     * USB CDC
     */
    static bool lineFromUsb();
#endif

    /**
     * Get command registry for module registration
     */
    static ICommandRegistry& getRegistry();

    // === Callbacks ===

    /**
     * Set callback for text changes (name, info, info2)
     */
    static void setTextCallback(TextChangeCallback callback);

    /**
     * Set callback for time changes
     */
    static void setTimeCallback(TimeChangeCallback callback);

    // === Authentication (FEATURE_SECURE_SERIAL) ===

    /**
     * Check if currently authenticated
     */
    static bool isAuthenticated();

    /**
     * Authenticate with the badge PIN, counted on the remote badge PIN counter
     * @return true if PIN is correct
     */
    static bool authenticate(const char* pin);

    /**
     * Logout (clear authentication and the transport's command history)
     */
    static void logout();

    /**
     * End the sessions of the given transports, wipe their command history
     * and discard their partial command lines, multiline paste and armed
     * byte interceptor.
     * Safe to call from any task: the sessions count as closed at once, the
     * shell task clears them before it next checks a session or reads input.
     * Locking the badge, USB suspend or disconnect and the disconnect of the
     * BLE console peer end sessions this way.
     * @param routes CONSOLE_ROUTE_* bits of the transports
     */
    static void requestSessionEnd(uint8_t routes);

    /**
     * Refresh the authentication-timeout timestamp so a long-running serial
     * activity (binary upload, multi-line paste) can keep the session alive
     * without having to execute periodic dummy commands.
     */
    static void touchAuthSession();

    /**
     * Check whether the login of the current session proved the badge PIN;
     * false for the session a bare AUTH opens on a badge without a PIN
     */
    static bool sessionHasPin();

    // === Commands that finish later ===

    /**
     * \brief Rest of a command, called once per main loop pass with the output
     *        routed to the transport of the command.
     * \return `true` once the command has printed its last line.
     */
    using CommandRest = bool (*)();

    /**
     * \brief Lets the running command finish on later passes of the main loop,
     *        so keys, display and auto-lock go on. The shell reads no further
     *        input until \p rest returns `true`.
     */
    static void finishLater(CommandRest rest);

    /// \brief Whether the transport of the running command still has its session.
    static bool commandSessionOpen();

    // === Confirmation on the badge ===

    /// Rest of a command that runs after the confirmation on the badge.
    using ConfirmedCommand = void (*)();

    /**
     * \brief Asks on the badge before the running command goes on. The shell
     *        reads no input until the prompt ends; N, 30 s without a key and
     *        the end of the session refuse the command with an error line.
     * \param message Question for the badge user (copied).
     * \param onYes Runs on the main loop after Y, output routed to the
     *        transport of the command.
     */
    static void confirmOnBadge(const char* message, ConfirmedCommand onYes);

    // === Speech output ===

    /**
     * \brief CONSOLE_ROUTE_* bit of the transport whose input is being
     *        processed, e.g. the transport of the running command.
     */
    static uint8_t currentRoute();

    /**
     * \brief CONSOLE_ROUTE_* bits of the transports with an open
     *        authenticated session (USB and UART share one session).
     */
    static uint8_t sessionRoutes();

    /**
     * \brief Prints lines above the prompt of one transport and draws the
     *        prompt and the pending input again.
     * \param route One CONSOLE_ROUTE_* bit.
     * \param lines UTF-8 lines ending in CR LF, each starting with
     *        a11y::ANNOUNCE_LINE_START, which erases the prompt; or a block
     *        starting with CR LF, which leaves the prompt line above it.
     */
    static void printAbovePrompt(uint8_t route, const char* lines);

    // === Built-in Commands ===

    /**
     * Register built-in system commands (HELP, PING, STATUS, etc.)
     */
    static void registerBuiltinCommands();

private:
    SerialCmd() = delete;  // Static-only class

    static void executeCommand(char* cmd);
    static char* trim(char* str);

    /**
     * \brief Direction selector for command-history navigation.
     */
    enum class HistoryDirection : uint8_t { OLDER, NEWER };

    /**
     * \brief Replaces the current input line with a history entry.
     * \param dir Navigation direction (older = arrow up, newer = arrow down).
     */
    static void handleHistoryNav(HistoryDirection dir);

    /**
     * \brief Runs a completed input line of the current transport.
     * \param line Line editor holding the submitted line.
     */
    static void submitLine(LineEditor& line);
};

} // namespace cdc::serial
