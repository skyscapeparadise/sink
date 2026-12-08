#pragma once

// Windows: on a crash, the call stack goes to crash.txt in sink's settings
// folder; when the main thread stops answering, every thread's stack goes to
// hang.txt (crash_log_win.cpp).

#include <string>

namespace crash_log {

// `config_root` is %APPDATA%\sink; nothing happens if it's empty. Call on
// the main thread: that's the thread the hang watchdog watches.
void install(const std::string& config_root);

// Once a frame, on the main thread: the watchdog's sign of life.
void heartbeat();

} // namespace crash_log
