#pragma once

// Small helpers for the Windows-only sources. sink keeps every string in
// UTF-8 internally; Windows APIs take UTF-16 ("wide") strings, so the
// conversions happen at the edge, here.

#if defined(_WIN32)

#include <windows.h>

#include <string>

namespace win {

inline std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

inline std::string narrow(const std::wstring& s) {
    if (s.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n, nullptr, nullptr);
    return out;
}

// An environment variable as UTF-8, or nullopt-like empty with `found` false.
// getenv() hands back the ANSI code page's idea of the value, which mangles
// any non-ASCII user name in a path.
inline bool get_env(const wchar_t* name, std::string& out) {
    const DWORD n = GetEnvironmentVariableW(name, nullptr, 0);
    if (n == 0) return false;
    std::wstring value(n, L'\0');
    const DWORD got = GetEnvironmentVariableW(name, value.data(), n);
    value.resize(got);
    out = narrow(value);
    return true;
}

// This program's own path, as UTF-8 with Windows separators.
inline std::string executable_path() {
    std::wstring buf(MAX_PATH, L'\0');
    for (;;) {
        const DWORD n = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (n == 0) return {};
        if (n < buf.size()) { buf.resize(n); break; }
        buf.resize(buf.size() * 2);
    }
    return narrow(buf);
}

// The folder it's in, with forward slashes like the paths sink builds.
inline std::string executable_dir() {
    std::string dir = executable_path();
    dir = dir.substr(0, dir.find_last_of('\\'));
    for (char& c : dir) if (c == '\\') c = '/';
    return dir;
}

// Closes a HANDLE when it goes out of scope.
struct Handle {
    HANDLE h = nullptr;
    Handle() = default;
    explicit Handle(HANDLE handle) : h(handle == INVALID_HANDLE_VALUE ? nullptr : handle) {}
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    Handle(Handle&& o) noexcept : h(o.h) { o.h = nullptr; }
    Handle& operator=(Handle&& o) noexcept { reset(); h = o.h; o.h = nullptr; return *this; }
    ~Handle() { reset(); }
    void reset() { if (h) CloseHandle(h); h = nullptr; }
    HANDLE release() { HANDLE r = h; h = nullptr; return r; }
    explicit operator bool() const { return h != nullptr; }
};

} // namespace win

#endif // _WIN32
