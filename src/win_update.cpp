// Updates on Windows, through WinSparkle.
//
// The Mac's Sparkle and WinSparkle read one appcast -- appcast.xml on the
// latest GitHub release, written by releases/publish_update.sh -- with an
// item per system: Sparkle takes the one marked sparkle:os="macos", WinSparkle
// the one marked "windows-x64". Both check the download's EdDSA signature
// against the same public key, so one signing key serves both.
//
// WinSparkle finds the feed URL and the key in sink.exe's resources
// (windows/sink.rc.in, filled in from CMakeLists.txt), and the app's name,
// company and version in its version information -- the version is what it
// compares with the feed's sparkle:version.
//
// Like Sparkle on the Mac, it's loaded at runtime rather than linked, and only
// when WinSparkle.dll sits beside sink.exe. vendor/build_windows_deps.sh keeps
// it out of the folder whose DLLs are copied next to every build, so a
// development build never offers to replace itself with a release; packaging
// puts it beside the installed sink.exe.

#include "win_update.hpp"
#include "win_util.hpp"

#include <SDL3/SDL.h>

namespace win_update {
namespace {

using VoidFn = void(__cdecl*)();
using IntFn = int(__cdecl*)();
using SetIntFn = void(__cdecl*)(int);
using SetCanShutdownFn = void(__cdecl*)(IntFn);
using SetShutdownRequestFn = void(__cdecl*)(VoidFn);

HMODULE g_dll = nullptr;
VoidFn g_check_with_ui = nullptr;
VoidFn g_cleanup = nullptr;

// WinSparkle asks before running a downloaded installer: sink can always
// close (its windows hold no unsaved documents) ...
int __cdecl can_shutdown() { return 1; }

// ... and then asks it to, from its own thread. Quitting goes the way the
// Exit menu item's does; SDL_PushEvent is safe from any thread.
void __cdecl shutdown_requested() {
    SDL_Event ev{};
    ev.type = SDL_EVENT_QUIT;
    SDL_PushEvent(&ev);
}

// Whether WinSparkle has a stored answer for automatic checks -- either the
// default set below on first run, or a choice made in its window since.
bool automatic_checks_configured() {
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Rain Multimedia\\sink\\WinSparkle", 0,
                      KEY_QUERY_VALUE, &key) != ERROR_SUCCESS) {
        return false;
    }
    const bool found = RegQueryValueExW(key, L"CheckForUpdates", nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS;
    RegCloseKey(key);
    return found;
}

template <typename Fn>
Fn get(const char* name) {
    return reinterpret_cast<Fn>(reinterpret_cast<void*>(GetProcAddress(g_dll, name)));
}

} // namespace

void start() {
    if (g_dll) return;
    const std::wstring path = win::widen(win::executable_dir() + "/WinSparkle.dll");
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) return;
    // By full path, and with its own dependencies looked for only beside it
    // and in System32 -- not in the current directory.
    g_dll = LoadLibraryExW(path.c_str(), nullptr,
                           LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!g_dll) {
        SDL_Log("updates unavailable: could not load WinSparkle.dll (error %lu)", GetLastError());
        return;
    }

    auto init = get<VoidFn>("win_sparkle_init");
    auto set_automatic = get<SetIntFn>("win_sparkle_set_automatic_check_for_updates");
    auto set_can_shutdown = get<SetCanShutdownFn>("win_sparkle_set_can_shutdown_callback");
    auto set_shutdown_request = get<SetShutdownRequestFn>("win_sparkle_set_shutdown_request_callback");
    g_check_with_ui = get<VoidFn>("win_sparkle_check_update_with_ui");
    g_cleanup = get<VoidFn>("win_sparkle_cleanup");
    if (!init || !set_automatic || !set_can_shutdown || !set_shutdown_request || !g_check_with_ui ||
        !g_cleanup) {
        SDL_Log("updates unavailable: WinSparkle.dll is missing functions sink uses");
        FreeLibrary(g_dll);
        g_dll = nullptr;
        return;
    }

    set_can_shutdown(&can_shutdown);
    set_shutdown_request(&shutdown_requested);
    // Daily checks from the start, as on the Mac (SUEnableAutomaticChecks),
    // rather than WinSparkle's "check automatically?" question on the second
    // launch. Only when nothing is stored, so turning them off in WinSparkle's
    // window sticks.
    if (!automatic_checks_configured()) set_automatic(1);
    init();
}

bool available() { return g_dll != nullptr; }

void check_now() {
    if (g_check_with_ui) g_check_with_ui();
}

void stop() {
    if (!g_dll) return;
    g_cleanup();
    // Left loaded: sink is exiting, and WinSparkle's threads are finished
    // with only once the process is.
    g_check_with_ui = nullptr;
}

} // namespace win_update
