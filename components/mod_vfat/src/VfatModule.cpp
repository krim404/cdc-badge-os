/**
 * \file VfatModule.cpp
 * \brief vFAT base module: Settings->Expert explorer + "VFAT" serial shell.
 */

#include "mod_vfat/VfatModule.h"
#include "VfatFs.h"
#include "VfatExplorerView.h"

#include "cdc_core/ModuleRegistry.h"
#include "serial_cmd/ICommandRegistry.h"
#include "serial_cmd/SubCommand.h"
#include "serial_cmd/Console.h"
#include "cdc_ui/I18n.h"
#include "cdc_views/HtmlViewerHook.h"
#include "cdc_core/Cp437.h"
#include "plugin_manager/PluginSerialCommands.h"
#include "plugin_manager/PluginStorage.h"
#include "cdc_core/Raii.h"
#include "cdc_core/StringUtils.h"

#include "esp_rom_crc.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace cdc::mod_vfat {

namespace {

using cdc::serial::Console;

/// Serial shell working directory, relative to the partition root.
std::string s_cwd;

/// Bytes read and printed per GET block.
constexpr size_t GET_BLOCK_SIZE = 512;

/// Root-relative path of `name`: from the partition root when it starts with
/// '/', else from the working directory.
std::string relOf(const std::string& name)
{
    if (!name.empty() && name.front() == '/') {
        const size_t start = name.find_first_not_of('/');
        return start == std::string::npos ? std::string() : name.substr(start);
    }
    return s_cwd.empty() ? name : s_cwd + "/" + name;
}

/// A file or folder name from the volume, made safe to print on a terminal.
std::string terminalSafe(const std::string& name)
{
    std::string out(name.size() + 1, '\0');
    cdc::core::copyTerminalSafe(name.c_str(), out.data(), out.size());
    out.resize(std::strlen(out.c_str()));
    return out;
}

/// True (and prints an error) when a USB host holds the volume over MSC, so
/// badge-side writes must be refused.
bool mscBusy()
{
    if (cdc::plugin_manager::PluginStorage::hostActive()) {
        Console::printf("ERR: usb storage active\r\n");
        return true;
    }
    return false;
}

std::string trimmed(const char* s)
{
    if (!s) return {};
    while (*s == ' ' || *s == '\t') ++s;
    std::string r(s);
    while (!r.empty() && (r.back() == ' ' || r.back() == '\t' ||
                          r.back() == '\r' || r.back() == '\n')) {
        r.pop_back();
    }
    // Serial input arrives as CP437 (the RX layer maps UTF-8 -> CP437); store
    // file names and contents as UTF-8 so the partition stays UTF-8.
    return cdc::core::cp437::toUtf8(r.c_str());
}

/// Translate the literal escapes \n, \t and \\ in a PUT payload.
std::string unescape(const std::string& in)
{
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '\\' && i + 1 < in.size()) {
            char n = in[i + 1];
            if (n == 'n')  { out.push_back('\n'); ++i; continue; }
            if (n == 't')  { out.push_back('\t'); ++i; continue; }
            if (n == '\\') { out.push_back('\\'); ++i; continue; }
        }
        out.push_back(in[i]);
    }
    return out;
}

void cmdList(const char* /*args*/)
{
    std::vector<FsEntry> es;
    bool truncated = false;
    // Admin serial shell shows the hidden system folder too.
    if (!fs::list(s_cwd, es, truncated, true)) { Console::printf("ERR: cannot list\r\n"); return; }
    for (const auto& e : es) {
        const std::string name = terminalSafe(e.name);
        if (e.is_dir) Console::printf("  [DIR]  %s\r\n", name.c_str());
        else          Console::printf("  %6lu  %s\r\n",
                                      static_cast<unsigned long>(e.size), name.c_str());
    }
    if (truncated) Console::printf("  ...(truncated)\r\n");
}

void cmdPwd(const char* /*args*/)
{
    Console::printf("/%s\r\n", terminalSafe(s_cwd).c_str());
}

void cmdCd(const char* args)
{
    std::string t = trimmed(args);
    if (t.empty() || t == "/") {
        s_cwd.clear();
    } else if (t == "..") {
        size_t p = s_cwd.find_last_of('/');
        if (p == std::string::npos) s_cwd.clear();
        else s_cwd.erase(p);
    } else {
        std::string cand = relOf(t);
        if (!fs::isDir(cand)) { Console::printf("ERR: no such directory\r\n"); return; }
        s_cwd = cand;
    }
    Console::printf("/%s\r\n", terminalSafe(s_cwd).c_str());
}

/// Print `len` bytes verbatim, NUL bytes included. `data[len]` must be '\0'.
void printBytes(const char* data, size_t len)
{
    for (size_t i = 0; i < len;) {
        Console::print(data + i);
        i += std::strlen(data + i);
        if (i < len) { Console::putchar('\0'); ++i; }
    }
}

/// GET <file>: print the whole file in blocks, then "\r\nOK <size> <crc32_hex>"
/// over the bytes printed.
void cmdGet(const char* args)
{
    std::string f = trimmed(args);
    if (f.empty()) { Console::printf("ERR: usage GET <file>\r\n"); return; }
    std::string abs;
    if (!fs::resolve(relOf(f), abs)) { Console::printf("ERR: bad path\r\n"); return; }
    auto file = cdc::core::openFile(abs.c_str(), "rb");
    if (!file) { Console::printf("ERR: not found\r\n"); return; }

    char block[GET_BLOCK_SIZE + 1];
    unsigned long size = 0;
    uint32_t crc = 0;
    size_t n = 0;
    while ((n = std::fread(block, 1, GET_BLOCK_SIZE, file.get())) > 0) {
        block[n] = '\0';
        crc = esp_rom_crc32_le(crc, reinterpret_cast<const uint8_t*>(block), n);
        size += n;
        printBytes(block, n);
    }
    if (std::ferror(file.get())) { Console::printf("\r\nERR: read failed\r\n"); return; }
    Console::printf("\r\nOK %lu %08lx\r\n", size, static_cast<unsigned long>(crc));
}

void cmdPut(const char* args)
{
    if (mscBusy()) return;
    std::string a = trimmed(args);
    size_t sp = a.find(' ');
    std::string f    = (sp == std::string::npos) ? a : a.substr(0, sp);
    std::string text = (sp == std::string::npos) ? std::string() : unescape(a.substr(sp + 1));
    if (f.empty()) { Console::printf("ERR: usage PUT <file> <text>\r\n"); return; }
    bool existed = fs::exists(relOf(f));
    bool ok = fs::writeText(relOf(f), text.data(), text.size());
    if (!ok)          Console::printf("ERR: write failed\r\n");
    else if (existed) Console::printf("OK: overwriting\r\n");
    else              Console::printf("OK\r\n");
}

void cmdDelete(const char* args)
{
    if (mscBusy()) return;
    std::string f = trimmed(args);
    if (f.empty()) { Console::printf("ERR: usage DELETE <file>\r\n"); return; }
    Console::printf(fs::removeFile(relOf(f)) ? "OK\r\n" : "ERR: not found\r\n");
}

void cmdMkdir(const char* args)
{
    if (mscBusy()) return;
    std::string d = trimmed(args);
    if (d.empty()) { Console::printf("ERR: usage MKDIR <name>\r\n"); return; }
    if (fs::exists(relOf(d))) { Console::printf("ERR: already exists\r\n"); return; }
    Console::printf(fs::makeDir(relOf(d)) ? "OK\r\n" : "ERR: failed\r\n");
}

void cmdRmdir(const char* args)
{
    if (mscBusy()) return;
    std::string d = trimmed(args);
    if (d.empty()) { Console::printf("ERR: usage RMDIR <name>\r\n"); return; }
    if (!fs::isDir(relOf(d))) { Console::printf("ERR: no such directory\r\n"); return; }
    std::vector<FsEntry> es;
    bool tr = false;
    fs::list(relOf(d), es, tr, true);
    if (!es.empty()) { Console::printf("ERR: not empty\r\n"); return; }
    Console::printf(fs::removeDir(relOf(d)) ? "OK\r\n" : "ERR: failed\r\n");
}

void cmdFree(const char* /*args*/)
{
    uint32_t totalKB = 0, freeKB = 0;
    if (!fs::stats(totalKB, freeKB)) { Console::printf("ERR\r\n"); return; }
    Console::printf("Total: %lu KB, Used: %lu KB, Free: %lu KB\r\n",
                    static_cast<unsigned long>(totalKB),
                    static_cast<unsigned long>(totalKB - freeKB),
                    static_cast<unsigned long>(freeKB));
}

void cmdReceive(const char* args)
{
    // RECEIVE <file> <size> <crc32_hex>: stream a binary file into the current
    // directory. Shares the plugin upload receiver: it replies READY, then
    // expects `size` raw bytes verified against `crc`.
    std::string a = trimmed(args);
    char name[128] = {0};
    unsigned long size = 0;
    unsigned long crc = 0;
    if (std::sscanf(a.c_str(), "%127s %lu %lx", name, &size, &crc) != 3 || size == 0) {
        Console::printf("ERR: usage RECEIVE <file> <size> <crc32_hex>\r\n");
        return;
    }
    const std::string rel = relOf(name);
    std::string abs;
    if (rel.empty() || !fs::resolve(rel, abs)) { Console::printf("ERR: bad path\r\n"); return; }
    cdc::plugin_manager::beginFileReceive(abs.c_str(), size, static_cast<uint32_t>(crc));
}

const cdc::serial::SubCommand kSubs[] = {
    {"LIST",    "",                   "List current directory",          cmdList},
    {"PWD",     "",                   "Print working directory",         cmdPwd},
    {"CD",      "<path>",             "Change directory (.. = up)",      cmdCd},
    {"GET",     "<file>",             "Print file, then OK <size> <crc>", cmdGet},
    {"PUT",     "<file> <text>",      "Write text (\\n -> newline)",     cmdPut},
    {"RECEIVE", "<file> <size> <crc>","Receive a binary file (stream)",  cmdReceive},
    {"DELETE",  "<file>",             "Delete a file",                   cmdDelete},
    {"MKDIR",   "<name>",             "Create a directory",              cmdMkdir},
    {"RMDIR",   "<name>",             "Remove an empty directory",       cmdRmdir},
    {"FREE",    "",                   "Show partition usage",            cmdFree},
    {nullptr, nullptr, nullptr, nullptr},
};

/// Command group name of the VFAT shell commands.
constexpr const char* kCmdModule = "vfat";

void cmdVfat(const char* args)
{
    cdc::serial::dispatchSubCommand("VFAT", args, kSubs);
}

cdc::ui::IView* filesView()
{
    VfatExplorerView::instance().openRoot(false);  // user view: system folder hidden
    return &VfatExplorerView::instance();
}

cdc::ui::IView* systemFilesView()
{
    VfatExplorerView::instance().openRoot(true);  // system view: system folder shown
    return &VfatExplorerView::instance();
}

}  // namespace

VfatModule& VfatModule::instance()
{
    static VfatModule inst;
    return inst;
}

bool VfatModule::init()
{
    cdc::core::ModuleRegistry::instance().registerModule(this);
    state_ = cdc::core::ServiceState::INITIALIZED;
    return true;
}

bool VfatModule::start()
{
    cdc::serial::getCommandRegistry().registerCommand(
        {"VFAT",
         "Plugin FAT shell: LIST/CD/PWD/GET/PUT/RECEIVE/DELETE/MKDIR/RMDIR/FREE",
         cmdVfat, kCmdModule, true, kSubs});

    // Markdown image links open local files in the image viewer.
    cdc::ui::setImageOpener([](const char* path) {
        VfatExplorerView::instance().openLocalImage(path);
    });

    state_ = cdc::core::ServiceState::STARTED;
    return true;
}

void VfatModule::stop()
{
    cdc::ui::setImageOpener(nullptr);
    cdc::serial::getCommandRegistry().unregisterModule(kCmdModule);
    state_ = cdc::core::ServiceState::STOPPED;
}

void VfatModule::onLock()
{
    s_cwd.clear();
}

uint8_t VfatModule::getMenuItems(cdc::core::ModuleMenuItem* items, uint8_t maxItems)
{
    if (!items || maxItems == 0) return 0;
    uint8_t n = 0;
    items[n++] = {
        cdc::ui::tr("core.files"),
        200,
        &filesView,
        nullptr,
        getName(),
        cdc::core::MenuLocation::MAIN_MENU,
        nullptr,
        "tool.files",
    };
    if (n < maxItems) {
        items[n++] = {
            cdc::ui::tr("core.system_files"),
            90,
            &systemFilesView,
            nullptr,
            getName(),
            cdc::core::MenuLocation::EXPERT_MENU,
            nullptr,
            "expert.system_files",
        };
    }
    return n;
}

}  // namespace cdc::mod_vfat

extern "C" void mod_vfat_register(void)
{
    cdc::core::ModuleRegistry::instance().registerInitializer([]() {
        auto& m = cdc::mod_vfat::VfatModule::instance();
        m.init();
    });
}
