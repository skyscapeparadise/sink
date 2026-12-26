#pragma once

// Running from the AppImage (releases/linux/build.sh).
//
// An AppImage's launcher describes itself to the program in environment
// variables, which every shell sink opened would pass on to everything run in
// it: APPDIR and APPIMAGE make other programs think they are the AppImage,
// and zsh takes ARGV0 as the name to start each command under. leave() takes
// them out before anything is started, keeping what sink itself needs.

#if defined(__linux__)

#include <climits>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unistd.h>

namespace appimage {

// The .AppImage file sink is running from, or empty when it isn't one. This,
// not /proc/self/exe, is the program to run again: that one is inside a mount
// that goes when this sink quits.
inline std::string& path() {
    static std::string p;
    return p;
}

inline void leave() {
    const char* dir = std::getenv("APPDIR");
    if (!dir || !*dir) return;
    // Only if they are about this sink: one started from a program that is
    // an AppImage itself inherits that program's.
    char exe[PATH_MAX];
    const ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n <= 0) return;
    exe[n] = '\0';
    const std::string root = std::string(dir) + "/";
    if (std::strncmp(exe, root.c_str(), root.size()) != 0) return;

    if (const char* file = std::getenv("APPIMAGE")) path() = file;
    // AppRun's stand-in libraries, for sink alone (see releases/linux/AppRun).
    // The loader has read this already, so taking it out changes nothing here.
    if (const char* libs = std::getenv("LD_LIBRARY_PATH")) {
        const std::string all = libs, ours = root + "usr/lib/sink/fallback";
        if (all == ours) unsetenv("LD_LIBRARY_PATH");
        else if (all.compare(0, ours.size() + 1, ours + ":") == 0) {
            setenv("LD_LIBRARY_PATH", all.c_str() + ours.size() + 1, 1);
        }
    }
    for (const char* var : { "APPDIR", "APPIMAGE", "ARGV0", "OWD" }) unsetenv(var);
}

} // namespace appimage

#endif
