/**
 * Command Registry Implementation
 * Manages registered commands and dispatches to handlers
 */

#include "serial_cmd/ICommandRegistry.h"
#include "serial_cmd/Console.h"
#include "serial_cmd/SubCommand.h"
#include "cdc_core/feature_flags.h"
#include "cdc_core/PinManager.h"
#include "cdc_log.h"
#include "esp_timer.h"
#if FEATURE_AGENT_DEBUG
#include "serial_cmd/AgentAuthWaiver.h"
#endif
#include <cstdio>
#include <cstring>
#include <cctype>

static const char* TAG = "CMDREGS";

namespace cdc::serial {

/**
 * \brief Maximum number of commands that can be registered.
 */
static constexpr size_t MAX_COMMANDS = 64;

static constexpr int64_t US_PER_MS = 1000;

#if FEATURE_SECURE_SERIAL
/**
 * \brief Returns whether a command runs without an authenticated session:
 *        liveness, login and the read-only version and help commands.
 * \param name Command name.
 * \return `true` for PING, AUTH, VERSION and HELP (case-insensitive).
 */
static bool isAuthFreeCommand(const char* name) {
    return strcasecmp(name, "PING") == 0 ||
           strcasecmp(name, "AUTH") == 0 ||
           strcasecmp(name, "VERSION") == 0 ||
           strcasecmp(name, "HELP") == 0;
}

/**
 * \brief Prints why the badge PIN refuses every input.
 * \param pm PIN manager.
 * \return void
 */
static void printBadgeBlock(cdc::core::PinManager& pm) {
    switch (pm.getBadgeBlock()) {
        case cdc::core::PinManager::BadgeBlock::RECORD_LOST:
            Console::printf("ERROR: PIN data lost. Factory reset on the badge required.\r\n");
            break;
        case cdc::core::PinManager::BadgeBlock::UNAVAILABLE:
            Console::printf("ERROR: Secure element error. Try again.\r\n");
            break;
        case cdc::core::PinManager::BadgeBlock::TIMER:
        case cdc::core::PinManager::BadgeBlock::NONE:
            Console::printf("ERROR: PIN locked. Wait %lu seconds.\r\n",
                            (unsigned long)(pm.getLockoutRemainingMs() / 1000));
            break;
    }
}
#endif

class CommandRegistry : public ICommandRegistry {
public:
    /**
     * \brief Sets external authentication status provider.
     * \param authCheck Callback returning current authentication state.
     * \return void
     */
    void setAuthProvider(bool (*authCheck)()) override {
        authCheck_ = authCheck;
    }

    /**
     * \brief Registers a command in the dispatch table.
     * \param cmd Command descriptor.
     * \return `true` if registration succeeded.
     */
    bool registerCommand(const Command& cmd) override {
        if (count_ >= MAX_COMMANDS) {
            LOG_W(TAG, "Command limit reached");
            return false;
        }

        // Check for duplicate
        for (size_t i = 0; i < count_; i++) {
            if (strcasecmp(commands_[i].name, cmd.name) == 0) {
                LOG_W(TAG, "Command '%s' already registered", cmd.name);
                return false;
            }
        }

        commands_[count_++] = cmd;
        LOG_I(TAG, "Registered command: %s (%s)", cmd.name, cmd.moduleName);
        return true;
    }

    /**
     * \brief Unregisters all commands belonging to one module.
     * \param moduleName Module name key.
     * \return void
     */
    void unregisterModule(const char* moduleName) override {
        if (!moduleName) return;

        size_t writeIdx = 0;
        for (size_t readIdx = 0; readIdx < count_; readIdx++) {
            if (commands_[readIdx].moduleName &&
                strcmp(commands_[readIdx].moduleName, moduleName) == 0) {
                // Skip this command (remove it)
                continue;
            }
            if (writeIdx != readIdx) {
                commands_[writeIdx] = commands_[readIdx];
            }
            writeIdx++;
        }
        count_ = writeIdx;
    }

    /**
     * \brief Sets the provider of the transport whose input is being processed.
     * \param transport Callback returning that transport's CONSOLE_ROUTE_* bit.
     * \return void
     */
    void setTransportProvider(uint8_t (*transport)()) override {
        transport_ = transport;
    }

    /**
     * \brief Arms a line interceptor for the current transport, or clears it.
     *        A different armed interceptor is ended first.
     * \param interceptor Interceptor callback, or nullptr.
     * \return void
     */
    void setLineInterceptor(LineInterceptor interceptor) override {
        if (lineInterceptor_ && lineInterceptor_ != interceptor) {
            if (!interceptor || lineOwner_ != currentTransport()) startPasteTail(lineOwner_);
            if (interceptor) endLineMode();
        }
        lineInterceptor_ = interceptor;
        lineOwner_ = currentTransport();
        renewLineMode();
    }

    /**
     * \brief Ends the input modes armed by the given transports.
     * \param transports CONSOLE_ROUTE_* bits.
     * \return `true` if a multiline input mode ended.
     */
    bool endInputModes(uint8_t transports) override {
        if (byteInterceptor_ && (byteOwner_ & transports)) {
            endByteMode();
        }
        if (!lineInterceptor_ || !(lineOwner_ & transports)) return false;
        startPasteTail(lineOwner_);
        endLineMode();
        return true;
    }

    /**
     * \brief Drops a byte of the current transport while the rest of a paste
     *        arrives and renews the quiet time.
     * \param byte Received byte.
     * \return `true` if the byte was dropped.
     */
    bool dropPasteTail(uint8_t byte) override {
        if (!inPasteTail()) return false;
        tailLastByteUs_ = esp_timer_get_time();
        if (byte != '\r' && byte != '\n') tailDropped_ = true;
        return true;
    }

    /**
     * \brief Returns whether the current transport still sends the rest of a paste.
     * \return `true` while its input is dropped.
     */
    bool inPasteTail() const override {
        return (tailRoutes_ & currentTransport()) != 0;
    }

    /**
     * \brief Ends the dropping once the quiet time passed.
     * \param dropped Set to `true` if text was dropped.
     * \return CONSOLE_ROUTE_* bits of the transports that run commands again.
     */
    uint8_t endPasteTail(bool& dropped) override {
        if (!tailRoutes_ ||
            esp_timer_get_time() - tailLastByteUs_ < PASTE_TAIL_QUIET_MS * US_PER_MS) {
            return 0;
        }
        const uint8_t routes = tailRoutes_;
        dropped = tailDropped_;
        tailRoutes_ = 0;
        tailDropped_ = false;
        return routes;
    }

    /**
     * \brief Ends the multiline input mode once its idle limit passed.
     * \return CONSOLE_ROUTE_* bit of the owning transport, 0 if none ended.
     */
    uint8_t endExpiredLineMode() override {
        if (!lineInterceptor_ || esp_timer_get_time() < lineDeadlineUs_) return 0;
        const uint8_t owner = lineOwner_;
        endLineMode();
        return owner;
    }

    /**
     * \brief Arms the byte interceptor for the current transport, or clears it.
     * \param interceptor Interceptor callback, or nullptr.
     * \param onEnd Called when the registry ends the mode.
     * \param expected Announced payload size in bytes.
     * \return void
     */
    void setByteInterceptor(ByteInterceptor interceptor, ByteModeEnded onEnd, size_t expected) override {
        byteInterceptor_ = interceptor;
        byteModeEnded_ = interceptor ? onEnd : nullptr;
        byteOwner_ = currentTransport();
        if (interceptor) byteProgress_ = {0, expected};
        renewByteMode();
    }

    /**
     * \brief Passes a byte of the current transport to the byte interceptor it
     *        armed and renews the idle deadline.
     * \param byte Received byte.
     * \return `true` if the interceptor consumed the byte.
     */
    bool feedByte(uint8_t byte) override {
        if (!byteInterceptor_ || byteOwner_ != currentTransport()) return false;
        renewByteMode();
        byteProgress_.received++;
        byteInterceptor_(byte);
        return true;
    }

    /**
     * \brief Ends the binary streaming mode once its idle limit passed.
     * \return CONSOLE_ROUTE_* bit of the owning transport, 0 if none ended.
     */
    uint8_t endExpiredByteMode() override {
        if (!byteInterceptor_ || esp_timer_get_time() < byteDeadlineUs_) return 0;
        const uint8_t owner = byteOwner_;
        startPasteTail(owner);
        endByteMode();
        return owner;
    }

    /**
     * \brief Returns the byte count of the armed or most recent binary
     *        streaming mode.
     * \return Bytes fed and the announced payload size.
     */
    ByteModeProgress byteModeProgress() const override {
        return byteProgress_;
    }

    /**
     * \brief Parses and executes one command line.
     * \param line Raw command line.
     * \return `true` if line was handled by registry/interceptor.
     */
    bool processCommand(const char* line) override {
        if (!line || !*line) return false;

        // Multiline input modes consume the raw lines of the transport that
        // armed them, but only while its session is still authenticated; a
        // logout or timeout ends the mode. Each consumed line renews the mode
        // and the session.
        if (lineInterceptor_ && lineOwner_ == currentTransport()) {
            if (authCheck_ && !authCheck_()) {
                if (lineInterceptor_) endLineMode();
            } else if (lineInterceptor_(line)) {
                renewLineMode();
                if (onCommandExecuted_) onCommandExecuted_();
                return true;
            }
        }

        // Find command name (first word)
        char cmdBuf[64];
        size_t cmdLen = 0;
        while (*line && !isspace(static_cast<unsigned char>(*line)) && cmdLen < sizeof(cmdBuf) - 1) {
            cmdBuf[cmdLen++] = *line++;
        }
        cmdBuf[cmdLen] = '\0';

        // Skip whitespace to get to arguments
        while (*line && isspace(static_cast<unsigned char>(*line))) line++;

#if FEATURE_AGENT_DEBUG
        const bool authWaived = agentAuthWaived(cmdBuf, cdc::core::PinManager::instance().isPinSet());
#else
        const bool authWaived = false;
#endif

#if FEATURE_SECURE_SERIAL
        // Check if PIN is blocked (lockout or retries exhausted)
        // When blocked, only PING is allowed (to check device is alive)
        auto& pm = cdc::core::PinManager::instance();
        if (pm.isBadgeBlocked()) {
            if (strcasecmp(cmdBuf, "PING") != 0) {
                printBadgeBlock(pm);
                return true;  // Command blocked
            }
            // PING is allowed even when blocked
        } else {
            // When secure serial is enabled, block all commands except the
            // auth-free set (and in the agent build agentAuthWaived()) when
            // not authenticated.
            bool isAllowedWithoutAuth = authWaived || isAuthFreeCommand(cmdBuf);
            if (!isAllowedWithoutAuth && authCheck_ && !authCheck_()) {
                Console::printf("ERROR: Not authenticated. Use AUTH <pin> to login.\r\n");
                return true;  // Command blocked
            }
        }
#endif

        // Find and execute command
        for (size_t i = 0; i < count_; i++) {
            if (strcasecmp(commands_[i].name, cmdBuf) == 0) {
                // Per-command auth check (for commands that require auth even when
                // FEATURE_SECURE_SERIAL is disabled)
                if (commands_[i].requiresAuth && !authWaived && authCheck_ && !authCheck_()) {
                    Console::printf("ERROR: Authentication required. Use AUTH <pin> first.\r\n");
                    return true;  // Command found but not executed
                }
                if (commands_[i].handler) {
                    commands_[i].handler(line);
                }
                // Signal successful command execution for timer reset
                if (onCommandExecuted_) {
                    onCommandExecuted_();
                }
                return true;
            }
        }

        Console::printf("ERROR: Unknown command '%s'\r\n", cmdBuf);
        Console::printf("Type 'HELP' for available commands.\r\n");
        return false;
    }

    /**
     * \brief Returns whether a line invokes a command registered with `secretArgs`.
     * \param line Command line, leading blanks allowed.
     * \return `true` if the first word names such a command.
     */
    bool hasSecretArgs(const char* line) const override {
        const char* name = nullptr;
        size_t nameLen = 0;
        const char* rest = nullptr;
        parseSubCommand(line, name, nameLen, rest);
        for (size_t i = 0; i < count_; i++) {
            if (subCommandEquals(name, nameLen, commands_[i].name)) {
                return commands_[i].secretArgs;
            }
        }
        return false;
    }

    /**
     * \brief Prints grouped help for all registered commands.
     * \return void
     */
    void showHelp() override {
        Console::printf("=== Available Commands ===\r\n");

        const bool authenticated = !authCheck_ || authCheck_();

        // Group by module
        const char* currentModule = nullptr;

        for (size_t i = 0; i < count_; i++) {
            if (!authenticated && !runsWithoutAuth(commands_[i])) continue;
            const char* module = commands_[i].moduleName ? commands_[i].moduleName : "system";

            if (!currentModule || strcmp(currentModule, module) != 0) {
                Console::printf("\r\n[%s]\r\n", module);
                currentModule = module;
            }

            Console::printf("  %-20s %s\r\n",
                           commands_[i].name,
                           commands_[i].help ? commands_[i].help : "");

            if (!commands_[i].subCommands) continue;
            for (const SubCommand* e = commands_[i].subCommands; e->name; ++e) {
                char head[kSubCommandHeadBufSize];
                if (e->args && *e->args) {
                    std::snprintf(head, sizeof(head), "%s %s", e->name, e->args);
                } else {
                    std::snprintf(head, sizeof(head), "%s", e->name);
                }
                Console::printf("    %-22s %s\r\n",
                               head, e->help ? e->help : "");
            }
        }

        Console::printf("\r\n");
        Console::flush();
    }

    /**
     * \brief Returns count of currently registered commands.
     * \return Number of registered commands.
     */
    size_t getCommandCount() const override {
        return count_;
    }

    /**
     * \brief Sets callback fired after successful command execution.
     * \param callback Completion callback.
     * \return void
     */
    void setOnCommandExecuted(void (*callback)()) override {
        onCommandExecuted_ = callback;
    }

private:
    /**
     * \brief Returns the transport whose input is being processed.
     * \return CONSOLE_ROUTE_* bit, 0 without a transport provider.
     */
    uint8_t currentTransport() const {
        return transport_ ? transport_() : 0;
    }

    /**
     * \brief Returns whether a command runs without an authenticated session.
     * \param cmd Registered command.
     * \return `true` if processCommand() runs it without a session.
     */
    bool runsWithoutAuth(const Command& cmd) const {
#if FEATURE_AGENT_DEBUG
        if (agentAuthWaived(cmd.name, cdc::core::PinManager::instance().isPinSet())) return true;
#endif
#if FEATURE_SECURE_SERIAL
        if (!isAuthFreeCommand(cmd.name)) return false;
#endif
        return !cmd.requiresAuth;
    }

    /**
     * \brief Moves the idle deadline of the binary streaming mode.
     * \return void
     */
    void renewByteMode() {
        byteDeadlineUs_ = esp_timer_get_time() + BYTE_MODE_IDLE_LIMIT_MS * US_PER_MS;
    }

    /**
     * \brief Clears the armed byte interceptor and tells its owner the mode ended.
     * \return void
     */
    void endByteMode() {
        const ByteModeEnded ended = byteModeEnded_;
        byteInterceptor_ = nullptr;
        byteModeEnded_ = nullptr;
        if (ended) ended();
    }

    /**
     * \brief Starts dropping the rest of a paste whose input mode ended.
     * \param owner CONSOLE_ROUTE_* bit of the pasting transport.
     * \return void
     */
    void startPasteTail(uint8_t owner) {
        tailRoutes_ |= owner;
        tailLastByteUs_ = esp_timer_get_time();
    }

    /**
     * \brief Moves the idle deadline of the multiline input mode.
     * \return void
     */
    void renewLineMode() {
        lineDeadlineUs_ = esp_timer_get_time() + LINE_MODE_IDLE_LIMIT_MS * US_PER_MS;
    }

    /**
     * \brief Clears the armed line interceptor and tells it its mode ended.
     * \return void
     */
    void endLineMode() {
        const LineInterceptor ended = lineInterceptor_;
        lineInterceptor_ = nullptr;
        ended(nullptr);
    }

    Command commands_[MAX_COMMANDS] = {};
    size_t count_ = 0;
    bool (*authCheck_)() = nullptr;
    void (*onCommandExecuted_)() = nullptr;
    uint8_t (*transport_)() = nullptr;
    LineInterceptor lineInterceptor_ = nullptr;
    uint8_t lineOwner_ = 0;
    int64_t lineDeadlineUs_ = 0;
    uint8_t tailRoutes_ = 0;       ///< Transports that still send the rest of a paste.
    int64_t tailLastByteUs_ = 0;
    bool tailDropped_ = false;
    ByteInterceptor byteInterceptor_ = nullptr;
    ByteModeEnded byteModeEnded_ = nullptr;
    uint8_t byteOwner_ = 0;
    int64_t byteDeadlineUs_ = 0;
    ByteModeProgress byteProgress_ = {0, 0};
};

/**
 * \brief Returns singleton command-registry interface.
 * \return Reference to global `ICommandRegistry` implementation.
 */
ICommandRegistry& getCommandRegistry() {
    static CommandRegistry* g_commandRegistry = new CommandRegistry();
    return *g_commandRegistry;
}

} // namespace cdc::serial
