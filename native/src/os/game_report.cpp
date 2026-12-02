// The game's own debug prints (OSReport, printf): MSL formats them and hands the text to
// __write_console, which on a development console goes out of the serial port. Here each
// finished line goes to the runtime's log as "game: ...". OSReport is chatty, so set
// MP5_GAME_REPORT=0 to keep the log quiet.
//
// Los mensajes de depuración del juego (OSReport, printf) van al registro del runtime.

#include "guest_memory.h"
#include "native_functions.h"
#include "runtime_log.h"

#include <cstdint>
#include <cstdlib>
#include <string>

namespace {

bool reports_wanted() {
    static const bool wanted = [] {
        const char* setting = std::getenv("MP5_GAME_REPORT");
        return setting == nullptr || std::string(setting) != "0";
    }();
    return wanted;
}

std::string g_line;

// int __write_console(__file_handle handle, unsigned char* buffer, size_t* count,
//                     __idle_proc idle_proc): writes *count bytes; 0 is success.
uint32_t WriteConsoleNative(uint32_t handle, uint32_t buffer, uint32_t count_address, uint32_t idle_proc) {
    if (count_address == 0 || !reports_wanted()) {
        return 0;
    }
    const uint32_t count = guest_memory::read32(count_address);
    for (uint32_t i = 0; i < count && i < 0x10000; ++i) {
        const char c = static_cast<char>(guest_memory::read8(buffer + i));
        if (c == '\n' || g_line.size() >= 512) {
            if (!g_line.empty()) {
                runtime_log::info("game", "%s", g_line.c_str());
            }
            g_line.clear();
            if (c == '\n') {
                continue;
            }
        }
        if (c != '\r') {
            g_line.push_back(c);
        }
    }
    return 0;
}
PPC_NATIVE_OVERRIDE(801724C0, WriteConsoleNative, uint32_t,
                    (uint32_t handle, uint32_t buffer, uint32_t count_address, uint32_t idle_proc),
                    (handle, buffer, count_address, idle_proc));

}  // namespace
