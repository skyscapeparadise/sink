#pragma once

// The few POSIX calls the tests use for scratch directories and the
// environment, given Windows equivalents so the same tests run on both.

#include <cstdlib>
#include <string>

#if defined(_WIN32)
#include <windows.h>
#include <direct.h>
#include <io.h>
#include <process.h>

inline int setenv(const char* name, const char* value, int /*overwrite*/) {
    return _putenv_s(name, value);
}
inline int unsetenv(const char* name) {
    return _putenv_s(name, "");
}
inline int mkdir(const char* path, int /*mode*/) {
    return _mkdir(path);
}

// A fresh directory under %TEMP%, in forward slashes like the paths sink
// builds. `tmpl`'s POSIX directory part is ignored; its name part is kept.
inline char* mkdtemp(char* tmpl) {
    static thread_local std::string result;
    std::string name = tmpl;
    const size_t slash = name.find_last_of('/');
    if (slash != std::string::npos) name = name.substr(slash + 1);
    const size_t x = name.find("XXXXXX");
    if (x != std::string::npos) name.erase(x);
    char temp[MAX_PATH];
    GetTempPathA(MAX_PATH, temp);
    std::string base = temp;
    for (char& c : base) if (c == '\\') c = '/';
    if (!base.empty() && base.back() == '/') base.pop_back();
    for (unsigned i = 0; i < 1000; ++i) {
        result = base + "/" + name + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(GetTickCount() + i);
        if (_mkdir(result.c_str()) == 0) return result.data();
    }
    return nullptr;
}

// A path with the backslashes cmd's builtins need, quoted.
inline std::string cmd_path(std::string path) {
    for (char& c : path) if (c == '/') c = '\\';
    return "\"" + path + "\"";
}
inline int run_cmd(const std::string& cmd) {
    return std::system(cmd.c_str());
}
#else
#include <unistd.h>
#endif
