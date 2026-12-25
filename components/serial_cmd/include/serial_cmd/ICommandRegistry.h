#pragma once

#include <cstdint>
#include <cstddef>

namespace cdc::serial {

/**
 * Command handler function type
 * @param args Arguments after command name (trimmed, null-terminated)
 */
using CommandHandler = void (*)(const char* args);

/**
 * Sub-command descriptor.
 *
 * Used to attach a list of sub-commands to a top-level Command. The registry
 * uses this for help output; dispatch is done with dispatchSubCommand() from
 * SubCommand.h, which walks the same table.
 */
struct SubCommand {
    const char* name;      ///< Sub-command keyword, e.g. "LIST". `nullptr` terminates the array.
    const char* args;      ///< Argument hint shown in HELP, e.g. "<ns> <key>". May be "" or nullptr.
    const char* help;      ///< One-line description.
    CommandHandler handler;///< Invoked with the args following the sub-command keyword.
};

/// Buffer size for the "<name> <args>" column built during HELP rendering.
constexpr size_t kSubCommandHeadBufSize = 80;

/**
 * Command entry for registration
 */
struct Command {
    const char* name;                       ///< Top-level command (e.g. "TOTP" or "PING").
    const char* help;                       ///< One-line summary shown in HELP.
    CommandHandler handler;                 ///< Top-level dispatcher / handler.
    const char* moduleName;                 ///< Command group of the registering module (HELP grouping, unregisterModule()).
    bool requiresAuth;                      ///< Whether the command needs an authenticated session.
    const SubCommand* subCommands = nullptr;///< Optional null-terminated sub-command table for HELP.
    bool secretArgs = false;                ///< Arguments may carry a PIN, passphrase or other secret: the line never enters the command history.
};

/**
 * Command Registry Interface
 *
 * Modules register their commands here. The registry handles:
 * - Command lookup and dispatch
 * - Help text generation
 * - Optional authentication requirements
 */
class ICommandRegistry {
public:
    virtual ~ICommandRegistry() = default;

    /**
     * Register a command
     * @param cmd Command definition
     * @return true if registered successfully
     */
    virtual bool registerCommand(const Command& cmd) = 0;

    /**
     * Unregister all commands from a module; a module calls this in stop()
     * for the commands it registered in start()
     * @param moduleName Command group name used in registration
     */
    virtual void unregisterModule(const char* moduleName) = 0;

    /**
     * Process a command line
     * @param line Full command line (command + arguments)
     * @return true if command was found and executed
     */
    virtual bool processCommand(const char* line) = 0;

    /**
     * Whether a command line invokes a command registered with `secretArgs`
     * @param line Command line, leading blanks allowed
     * @return true if the first word names such a command (case-insensitive)
     */
    virtual bool hasSecretArgs(const char* line) const = 0;

    /**
     * Show help for the commands the current transport may run: all of them
     * in an authenticated session, otherwise only those that run without one
     */
    virtual void showHelp() = 0;

    /**
     * Get number of registered commands
     */
    virtual size_t getCommandCount() const = 0;

    /**
     * Set authentication provider callback
     * @param authCheck Function that returns true if session is authenticated
     */
    virtual void setAuthProvider(bool (*authCheck)()) = 0;

    /**
     * Set callback for successful command execution
     * Used to reset auth timer when FEATURE_SECURE_SERIAL is enabled
     */
    virtual void setOnCommandExecuted(void (*callback)()) = 0;

    /**
     * Set the provider of the transport whose input is being processed
     * @param transport Function returning the CONSOLE_ROUTE_* bit of that transport
     */
    virtual void setTransportProvider(uint8_t (*transport)()) = 0;

    /**
     * Line interceptor for multiline input modes (e.g., vCard paste).
     * Called before normal command dispatch with the lines of the transport
     * that armed it, and only while that transport's session is authenticated.
     * Return true to consume the line, false for normal processing.
     *
     * Called with nullptr when the registry ends the mode: the session of the
     * owning transport ended, no line arrived for LINE_MODE_IDLE_LIMIT_MS, a
     * line of the owning transport was too long, or another interceptor was
     * armed. The callback then drops its collected input; its return value is
     * ignored.
     */
    using LineInterceptor = bool (*)(const char* line);

    /// A multiline input mode ends after this long without a line from its transport.
    static constexpr uint32_t LINE_MODE_IDLE_LIMIT_MS = 30 * 1000;

    /// A paste is over once its transport sent nothing for this long.
    static constexpr uint32_t PASTE_TAIL_QUIET_MS = 500;

    /**
     * Arm a line interceptor for the transport whose command is running, or
     * clear it. Once a mode ended other than by its idle limit, the rest of
     * the paste is dropped (dropPasteTail()). A module clears only its own interceptor, from its callback or
     * command handler.
     * @param interceptor Callback, or nullptr to clear
     */
    virtual void setLineInterceptor(LineInterceptor interceptor) { (void)interceptor; }

    /**
     * End the multiline input mode and the byte interceptor armed by any of
     * the given transports
     * @param transports CONSOLE_ROUTE_* bits
     * @return true if a multiline input mode ended
     */
    virtual bool endInputModes(uint8_t transports) = 0;

    /**
     * End the multiline input mode once LINE_MODE_IDLE_LIMIT_MS passed without
     * a line from its transport
     * @return CONSOLE_ROUTE_* bit of the transport whose mode ended, 0 if none
     */
    virtual uint8_t endExpiredLineMode() = 0;

    /**
     * Drop a byte that follows an ended multiline input mode in the same paste
     * @param byte Received byte of the transport whose input is being processed
     * @return true if the byte belongs to such a paste and was dropped
     */
    virtual bool dropPasteTail(uint8_t byte) = 0;

    /**
     * Whether input of the transport being processed is dropped as the rest
     * of a paste
     */
    virtual bool inPasteTail() const = 0;

    /**
     * End the dropping once PASTE_TAIL_QUIET_MS passed without a byte. Call it
     * only when no input is left to read.
     * @param dropped Set to true if text, not only line ends, was dropped
     * @return CONSOLE_ROUTE_* bits of the transports that run commands again, 0 if none
     */
    virtual uint8_t endPasteTail(bool& dropped) = 0;

    /**
     * Byte interceptor for binary streaming modes (e.g. raw plugin upload).
     *
     * While installed, every byte received from the transport that armed it is
     * passed directly to the handler instead of being echoed, accumulated in
     * the line buffer or dispatched as a command. Other transports keep their
     * normal line parsing. The interceptor removes itself once the expected
     * payload size has been received by calling `setByteInterceptor(nullptr)`.
     */
    using ByteInterceptor = void (*)(uint8_t byte);

    /**
     * Called when the registry ends the binary streaming mode: the session of
     * the owning transport ended or no byte arrived for
     * BYTE_MODE_IDLE_LIMIT_MS. The callback drops the partial payload. Not
     * called when the interceptor clears itself.
     */
    using ByteModeEnded = void (*)();

    /// A binary streaming mode ends after this long without a byte from its transport.
    static constexpr uint32_t BYTE_MODE_IDLE_LIMIT_MS = 15 * 1000;

    /// Bytes fed to a binary streaming mode and the payload size its owner announced.
    struct ByteModeProgress {
        size_t received;
        size_t expected;
    };

    /**
     * Arm the byte interceptor for the transport whose command is running, or
     * clear it. While set, line-based parsing of that transport is fully
     * bypassed. Arming starts a new byte count.
     * @param interceptor Callback, or nullptr to clear
     * @param onEnd Called when the registry ends the mode
     * @param expected Announced payload size in bytes
     */
    virtual void setByteInterceptor(ByteInterceptor interceptor, ByteModeEnded onEnd = nullptr,
                                    size_t expected = 0) {
        (void)interceptor;
        (void)onEnd;
        (void)expected;
    }

    /**
     * Pass one byte to the byte interceptor of the transport whose input is
     * being processed, renewing the idle deadline of its mode
     * @param byte Received byte
     * @return true if an interceptor armed by that transport consumed it
     */
    virtual bool feedByte(uint8_t byte) { (void)byte; return false; }

    /**
     * End the binary streaming mode once BYTE_MODE_IDLE_LIMIT_MS passed
     * without a byte from its transport. The rest of the payload is dropped
     * like the rest of a paste (dropPasteTail())
     * @return CONSOLE_ROUTE_* bit of the transport whose mode ended, 0 if none
     */
    virtual uint8_t endExpiredByteMode() = 0;

    /**
     * Progress of the armed binary streaming mode, or of the most recent one
     * after it ended
     * @return Bytes fed and the announced payload size
     */
    virtual ByteModeProgress byteModeProgress() const = 0;
};

// Get global command registry instance
ICommandRegistry& getCommandRegistry();

} // namespace cdc::serial
