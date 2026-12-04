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
    if (name == L"sinkdemo" || name == L"sinksing") {
        // sink plays it; this waits until it's over (PTYBridge::demo_end),
        // so the shell isn't at a prompt meanwhile. Run from anywhere but a
        // pane in sink, it just succeeds.
        std::string base;
        if (win::get_env(L"SINK_DEMO_EVENTS", base) && !base.empty()) {
            const std::wstring w = win::widen(base);
            HANDLE ready = OpenEventW(EVENT_MODIFY_STATE, FALSE, (w + L"-ready").c_str());
            HANDLE done = OpenEventW(SYNCHRONIZE, FALSE, (w + L"-done").c_str());
            if (ready && done) {
                SetEvent(ready);
                WaitForSingleObject(done, 30 * 60 * 1000);
            }
            if (ready) CloseHandle(ready);
            if (done) CloseHandle(done);
        }
        return 0;
    }

    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i) args.push_back(win::narrow(argv[i]));

    // The picture goes out as an escape sequence, which the console passes
    // on only with VT processing on. PowerShell and Git Bash leave it on for
    // what they run; WSL doesn't, and the picture came out as text.
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD mode = 0;
    const bool console = GetConsoleMode(out, &mode) != 0;
    if (console) SetConsoleMode(out, mode | ENABLE_PROCESSED_OUTPUT | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
    const int status = sinkview::run(args);
    if (console) SetConsoleMode(out, mode);
    return status;
}
