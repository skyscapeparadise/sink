// PTYBridge on Windows, end to end: each supported shell started through
// ConPTY, told to compute something, and read back -- so the answer proves the
// shell ran the command rather than the console echoing what was typed. Then
// resized, exited, and shut down. Shells that aren't installed are reported
// and skipped. Labelled "integration": it starts real shells.

#include "pty_bridge.hpp"

#include <windows.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

static int checks_failed = 0;
static int checks_run = 0;

#define CHECK(cond)                                                          \
    do {                                                                     \
        ++checks_run;                                                        \
        if (!(cond)) {                                                       \
            ++checks_failed;                                                 \
            std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);      \
        }                                                                    \
    } while (0)

using Clock = std::chrono::steady_clock;

// Reads until `needle` shows up in what the shell has written, or `seconds`
// pass. Returns everything read.
static std::string read_until(PTYBridge& pty, const std::string& needle, double seconds, bool& found) {
    std::string all;
    std::vector<char> chunk;
    const auto deadline = Clock::now() + std::chrono::duration<double>(seconds);
    found = false;
    while (Clock::now() < deadline) {
        pty.read_pending(chunk);
        all.append(chunk.begin(), chunk.end());
        if (all.find(needle) != std::string::npos) { found = true; break; }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return all;
}

struct ShellCase {
    const char* name;
    const char* command;    // what [shell] command would say
    std::vector<std::string> args;
    const char* compute;    // a line that prints sink-42 only if the shell evaluates it
};

static void run_case(const ShellCase& c) {
    PTYBridge::ShellSettings s;
    s.command = c.command;
    s.args = c.args;
    if (!c.command[0]) {
        // The default shell: PowerShell.
    } else if (PTYBridge::find_program(c.command).empty()) {
        std::printf("skip %s: not installed\n", c.name);
        return;
    }
    PTYBridge::set_shell_settings(s);
    PTYBridge pty;
    CHECK(pty.spawn(100, 30));
    CHECK(pty.is_running());

    pty.write_to_pty(c.compute, std::strlen(c.compute));
    pty.write_to_pty("\r", 1);
    bool found = false;
    const std::string out = read_until(pty, "sink-42", 30.0, found);
    if (!found) std::printf("%s: no sink-42 in:\n%s\n", c.name, out.c_str());
    CHECK(found);

    pty.resize_pty(120, 40);

    // exit ends the session, and sink notices on its own.
    pty.write_to_pty("exit\r", 5);
    const auto deadline = Clock::now() + std::chrono::seconds(15);
    std::vector<char> drain;
    while (pty.is_running() && Clock::now() < deadline) {
        pty.read_pending(drain);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    if (pty.is_running()) std::printf("%s: still running after exit\n", c.name);
    CHECK(!pty.is_running());

    const auto before = Clock::now();
    pty.shutdown();
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - before).count();
    if (ms > 2000) std::printf("%s: shutdown took %lld ms\n", c.name, static_cast<long long>(ms));
    CHECK(ms < 2000);
    std::printf("ok   %s\n", c.name);
}

// A shell killed from under a busy session: shutdown() must not hang even
// while it's printing as fast as it can (ClosePseudoConsole blocks when
// nobody drains the output -- see pty_bridge_win.cpp).
static void test_shutdown_while_flooding() {
    PTYBridge::set_shell_settings({ "cmd", { "/q", "/k" }, false, {}, "" });
    PTYBridge pty;
    CHECK(pty.spawn(80, 24));
    const char* flood = "for /l %i in (1,1,1000000) do @echo flooding the console %i\r";
    pty.write_to_pty(flood, std::strlen(flood));
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    const auto before = Clock::now();
    pty.shutdown();
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - before).count();
    if (ms > 2000) std::printf("flood: shutdown took %lld ms\n", static_cast<long long>(ms));
    CHECK(ms < 2000);
    std::printf("ok   shutdown while flooding\n");
}

// With the integration on, the shell's first prompt carries its marks:
// OSC 133;A where the prompt starts, and the directory in the form sink reads
// from that shell (OSC 7, or OSC 9;9 from cmd).
static void test_integration(const char* name, const char* command, const char* cwd_mark) {
    if (command[0] && PTYBridge::find_program(command).empty()) {
        std::printf("skip %s integration: not installed\n", name);
        return;
    }
    PTYBridge::set_shell_integration_enabled(true);
    PTYBridge::ShellSettings s;
    s.command = command;
    PTYBridge::set_shell_settings(s);
    PTYBridge pty;
    CHECK(pty.spawn(100, 30));
    bool found = false;
    std::string out = read_until(pty, "\x1b]133;B", 30.0, found);
    const bool marked = out.find("\x1b]133;A") != std::string::npos && out.find(cwd_mark) != std::string::npos;
    if (!found || !marked) {
        std::printf("%s integration: marks missing in:\n", name);
        for (unsigned char ch : out) std::printf(ch == 27 ? "<ESC>" : ch == 7 ? "<BEL>" : "%c", ch);
        std::printf("\n");
    }
    CHECK(found && marked);
    pty.shutdown();
    PTYBridge::set_shell_integration_enabled(false);
    const size_t at = out.find(cwd_mark);
    const size_t end = at == std::string::npos ? at : out.find('\a', at);
    const std::string where = end == std::string::npos ? std::string() : out.substr(at + 2, end - at - 2);
    if (found && marked) std::printf("ok   %s integration (%s)\n", name, where.c_str());
}

// sinkview.exe's picture (the kitty graphics protocol: an APC sequence)
// comes through ConPTY to sink. The one built into Windows 10 drops APC
// sequences; the bundled one passes them through.
static void test_sinkview_through_conpty() {
    wchar_t self[MAX_PATH];
    const DWORD n = GetModuleFileNameW(nullptr, self, MAX_PATH);
    std::wstring viewer(self, n);
    viewer = viewer.substr(0, viewer.find_last_of(L'\\')) + L"\\sinkview.exe";
    if (GetFileAttributesW(viewer.c_str()) == INVALID_FILE_ATTRIBUTES) {
        std::printf("skip sinkview: not built\n");
        return;
    }
    // A 1x1 red PNG.
    static const unsigned char kPng[] = {
        0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00, 0x00, 0x0D, 0x49, 0x48, 0x44, 0x52,
        0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02, 0x00, 0x00, 0x00, 0x90, 0x77, 0x53,
        0xDE, 0x00, 0x00, 0x00, 0x0C, 0x49, 0x44, 0x41, 0x54, 0x08, 0xD7, 0x63, 0xF8, 0xCF, 0xC0, 0x00,
        0x00, 0x03, 0x01, 0x01, 0x00, 0x18, 0xDD, 0x8D, 0xB0, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4E,
        0x44, 0xAE, 0x42, 0x60, 0x82,
    };
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    const std::wstring png = std::wstring(temp) + L"sink-sinkview-test.png";
    HANDLE f = CreateFileW(png.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    DWORD written = 0;
    WriteFile(f, kPng, sizeof(kPng), &written, nullptr);
    CloseHandle(f);

    auto narrow = [](const std::wstring& w) {
        std::string s(WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr), '\0');
        WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, s.data(), static_cast<int>(s.size()), nullptr, nullptr);
        s.resize(s.size() - 1);
        return s;
    };
    PTYBridge::set_shell_settings(PTYBridge::ShellSettings{});
    PTYBridge pty;
    CHECK(pty.spawn(100, 30));
    const std::string line = "& '" + narrow(viewer) + "' '" + narrow(png) + "'; 'sv-' + 'done'\r";
    pty.write_to_pty(line.data(), line.size());
    bool found = false;
    const std::string out = read_until(pty, "sv-done", 30.0, found);
    const bool picture = out.find("\x1b_G") != std::string::npos;
    if (!picture) std::printf("sinkview: no kitty graphics sequence came through\n");
    CHECK(found && picture);
    pty.shutdown();
    DeleteFileW(png.c_str());
    if (found && picture) std::printf("ok   sinkview through ConPTY\n");
}

int main() {
    PTYBridge::set_shell_integration_enabled(false);
    const ShellCase cases[] = {
        { "PowerShell (default)", "", {}, "echo \"sink-$(40+2)\"" },
        { "cmd", "cmd", {}, "set /a x=40+2 >nul & call echo sink-%x%" },
        { "Git Bash", "C:\\Program Files\\Git\\bin\\bash.exe", {}, "echo sink-$((40+2))" },
        { "WSL", "wsl", {}, "echo sink-$((40+2))" },
    };
    for (const ShellCase& c : cases) run_case(c);
    test_shutdown_while_flooding();

    test_integration("PowerShell", "", "\x1b]7;file:///");
    test_integration("cmd", "cmd", "\x1b]9;9;");
    test_integration("Git Bash", "C:\\Program Files\\Git\\bin\\bash.exe", "\x1b]7;file://");
    test_integration("WSL", "wsl", "\x1b]7;file://");
    test_sinkview_through_conpty();

    std::printf("%d checks, %d failed\n", checks_run, checks_failed);
    return checks_failed == 0 ? 0 : 1;
}
