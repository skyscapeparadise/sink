// sinkview.exe: the console program shells in sink run (Windows).
//
// On macOS `sinkview` is sink's own binary run as `sink --view`. On Windows
// sink.exe is a GUI program, and a GUI program can't write to the console
// it's started from, so pictures go out through this small console program
// instead. It's also the other stub commands: copied as sinkdemo.exe and
// sinksing.exe (pty_bridge_win.cpp's stub_bin_dir), it does nothing but
// succeed, since sink itself plays those when it sees them typed. As .exe
// files rather than batch files, Git Bash runs them by bare name too.
//
// Linked to nothing sink.exe carries in DLLs (zlib statically), since the
// copies run from %APPDATA%\sink\bin, away from sink.exe and its DLLs.

#include "sinkview.hpp"
#include "win_util.hpp"

#include <cwctype>
#include <string>
#include <vector>

int wmain(int argc, wchar_t** argv) {
    std::wstring name = argc > 0 ? argv[0] : L"";
    const size_t slash = name.find_last_of(L"\\/");
    if (slash != std::wstring::npos) name = name.substr(slash + 1);
    for (wchar_t& c : name) c = static_cast<wchar_t>(std::towlower(c));
    if (name.size() > 4 && name.compare(name.size() - 4, 4, L".exe") == 0) name.resize(name.size() - 4);
    if (name == L"sinkdemo" || name == L"sinksing") return 0;

    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i) args.push_back(win::narrow(argv[i]));
    return sinkview::run(args);
}
