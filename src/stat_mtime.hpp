#pragma once

// A stat's modification time in nanoseconds. macOS calls the field
// st_mtimespec; POSIX (Linux) calls it st_mtim. Not on Windows, whose
// struct stat has neither (callers use GetFileAttributesExW there).

#if !defined(_WIN32)

#include <cstdint>
#include <sys/stat.h>

inline int64_t stat_mtime_ns(const struct stat& st) {
#if defined(__APPLE__)
    const struct timespec& t = st.st_mtimespec;
#else
    const struct timespec& t = st.st_mtim;
#endif
    return static_cast<int64_t>(t.tv_sec) * 1000000000 + t.tv_nsec;
}

#endif
