#pragma once

#include <string>

// A file's path, dropped on a terminal, as the shell should get it: in
// quotes, for spaces and anything else the shell would read.
//
// Single quotes take everything in them literally. A single quote in the path
// ends them, adds an escaped one (\') and starts them again. Windows' shells
// get double quotes, which cmd, PowerShell and Git Bash all read, and which
// a Windows path can't contain.
inline std::string quoted_dropped_path(const std::string& path) {
#if defined(_WIN32)
    return "\"" + path + "\"";
#else
    std::string out = "'";
    for (char c : path) {
        if (c == '\'') out += "'\\''";
        else out += c;
    }
    return out + "'";
#endif
}
