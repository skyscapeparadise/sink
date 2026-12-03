// PTYBridge on Windows, end to end: each supported shell started through
// ConPTY, told to compute something, and read back -- so the answer proves the
// shell ran the command rather than the console echoing what was typed. Then
// resized, exited, and shut down. Shells that aren't installed are reported
// and skipped. Labelled "integration": it starts real shells.

#include "pty_bridge.hpp"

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

    std::printf("%d checks, %d failed\n", checks_run, checks_failed);
    return checks_failed == 0 ? 0 : 1;
}
