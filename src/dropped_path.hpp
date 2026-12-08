#pragma once

#include <cctype>
#include <string>

// A file's path, dropped on a terminal, as the shell should get it: in
// quotes, for spaces and anything else the shell would read.
//
// Single quotes take everything in them literally. A single quote in the path
// ends them, adds an escaped one (\') and starts them again.
//
// On Windows it depends on the shell (`shell`, PTYBridge::program_name):
//  - PowerShell (powershell, pwsh): single quotes, a single quote in the path
//    doubled. Its double quotes would expand $ and ` -- C:\$Recycle.Bin,
//    price$5.txt -- and so would turn a path into something else. It takes
//    the curly single quotes as quotes too, so those are doubled as well.
//  - Git Bash (bash): single quotes, as on the Mac; the backslashes stay.
//  - WSL (wsl): the path as Linux sees it, C:\Users\moon -> /mnt/c/Users/moon,
//    and \\wsl$\Ubuntu\home\moon (or \\wsl.localhost\...) -> /home/moon,
//    single-quoted. A Windows path means nothing to a Linux program.
//  - cmd, and anything else: double quotes, which a Windows path can't
//    contain.
namespace dropped_path_detail {

inline std::string posix_single_quoted(const std::string& path) {
    std::string out = "'";
    for (char c : path) {
        if (c == '\'') out += "'\\''";
        else out += c;
    }
    return out + "'";
}

#if defined(_WIN32)
inline std::string powershell_single_quoted(const std::string& path) {
    std::string out = "'";
    for (size_t i = 0; i < path.size(); ++i) {
        out += path[i];
        if (path[i] == '\'') { out += '\''; continue; }
        // U+2018..U+201B (E2 80 98..9B), which PowerShell also reads as a
        // single quote: doubled the same way.
        if (static_cast<unsigned char>(path[i]) == 0xE2 && i + 2 < path.size() &&
            static_cast<unsigned char>(path[i + 1]) == 0x80 &&
            static_cast<unsigned char>(path[i + 2]) >= 0x98 && static_cast<unsigned char>(path[i + 2]) <= 0x9B) {
            out += path.substr(i + 1, 2);
            out += path.substr(i, 3);
            i += 2;
        }
    }
    return out + "'";
}

inline std::string wsl_path(const std::string& path) {
    std::string p = path;
    for (char& c : p) if (c == '\\') c = '/';
    for (const char* prefix : { "//wsl$/", "//wsl.localhost/" }) {
        const std::string pre = prefix;
        if (p.size() > pre.size() && p.compare(0, pre.size(), pre) == 0) {
            // //wsl$/<distro>/rest -> /rest
            const size_t slash = p.find('/', pre.size());
            return slash == std::string::npos ? "/" : p.substr(slash);
        }
    }
    if (p.size() >= 2 && std::isalpha(static_cast<unsigned char>(p[0])) && p[1] == ':') {
        std::string out = "/mnt/";
        out += static_cast<char>(std::tolower(static_cast<unsigned char>(p[0])));
        return out + p.substr(2);
    }
    return p;  // a network path, say: as it is, in Linux's slashes
}
#endif

} // namespace dropped_path_detail

inline std::string quoted_dropped_path(const std::string& path, const std::string& shell = "") {
    using namespace dropped_path_detail;
#if defined(_WIN32)
    if (shell == "powershell" || shell == "pwsh") return powershell_single_quoted(path);
    if (shell == "bash") return posix_single_quoted(path);
    if (shell == "wsl") return posix_single_quoted(wsl_path(path));
    return "\"" + path + "\"";
#else
    (void)shell;
    return posix_single_quoted(path);
#endif
}
