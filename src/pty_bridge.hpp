#pragma once

#include <string>
#include <vector>
#include <mutex>
#include <thread>
#include <atomic>
#include <functional>
#include <sys/types.h>

class PTYBridge {
public:
    PTYBridge();
    ~PTYBridge();

    // `cwd` is where the shell should start. Empty means inherit sink's own,
    // which is what a first window gets; a new tab or split passes the
    // directory the pane it came from reported through OSC 7.
    // The cell size in pixels goes in the size the shell is told too, so a
    // program can tell how big a picture will look (see sinkview).
    bool spawn(int cols, int rows, const std::string& cwd = std::string(), int cell_px_w = 0, int cell_px_h = 0);
    void shutdown();

    // Send resize dimensions to the OS pseudo-terminal. The pixel sizes fill
    // in ws_xpixel/ws_ypixel, which were left at 0 before: programs that ask
    // the kernel how big the window is in pixels (via TIOCGWINSZ) got zero and
    // had to guess.
    void resize_pty(int cols, int rows, int cell_px_w = 0, int cell_px_h = 0);

    // sinkdemo and sinksing play in sink while the shell runs a stub of
    // each. On Windows the stub (sinkview_main.cpp) waits until demo_end()
    // lets it go, so the shell doesn't sit at a prompt meanwhile: ConPTY
    // passes on only what the shell changes, and PowerShell keeps its own
    // idea of where its prompt is, so a prompt from before the demo came
    // back as a blank window (sinkdemo) or over the lyrics (sinksing).
    // demo_begin() before the line goes to the shell; demo_end() once sink
    // has put its cursor where the prompt should go, which it has ConPTY take
    // too, then lets the stub go. True when a stub was waiting, and the shell
    // will print a prompt there itself; false (always, on macOS) when the
    // caller should ask for one. Called on the demo's thread.
    void demo_begin();
    bool demo_end();

    // Write input bytes (characters or escapes) to the shell
    bool write_to_pty(const char* data, size_t size);

    // Writes as much of `data` as can go right now and returns how much
    // that was: never waits, neither for the write lock (held through a
    // paste) nor for room in the shell's input. For the reader thread's
    // replies -- if it blocked here while the shell was blocked writing
    // output, nobody would read that output and neither would move. Only
    // with an output handler, whose pty is non-blocking.
    size_t write_without_waiting(const char* data, size_t size);

    // With a handler, the reader thread hands each chunk it reads straight
    // to it -- on the reader thread -- instead of keeping it for
    // read_pending(), and calls it with (nullptr, 0) whenever 100ms pass with
    // nothing to read, so the handler can act on time passing (letting go of
    // a synchronized update held too long). The pty is made non-blocking.
    // Set before spawn(). See docs/threading-plan.md, phase 3.
    void set_output_handler(std::function<void(const char*, size_t)> handler) { output_handler_ = std::move(handler); }

    // Hands over everything the reader thread has accumulated since the last
    // call. `out` is cleared and then *swapped* with the internal buffer, so
    // passing the same vector back every frame lets the two sides trade one
    // pair of allocations indefinitely and never grow either again.
    void read_pending(std::vector<char>& out);

    bool is_running() const { return running_; }

    // Whether shells start with sink's shell integration (shell_integration.hpp).
    // Set from the config before spawning; applies to shells started after.
    static void set_shell_integration_enabled(bool enabled) { shell_integration_enabled_ = enabled; }

    // sink.toml's [shell]: what to run in new terminals and how. Applies to
    // shells started after it's set.
    struct ShellSettings {
        std::string command;             // a path, a name to look up, or "" for the login shell
        std::vector<std::string> args;
        bool login = true;
        std::vector<std::pair<std::string, std::string>> env;
        std::string working_directory;   // absolute; "" for home
    };
    static void set_shell_settings(const ShellSettings& settings) { shell_settings_ = settings; }

    // A shell picked for one terminal (the menu's New Tab with Shell), in
    // place of [shell] command and args; [shell] env and the rest still
    // apply. Set before spawn(); an empty path means [shell]'s.
    struct ShellChoice {
        std::string label;              // as the menu shows it: "PowerShell", "Ubuntu"
        std::string path;               // the executable
        std::vector<std::string> args;  // "-d", "Ubuntu" for a WSL distro
    };
    void set_shell(const ShellChoice& choice) { shell_choice_ = choice; }
    const ShellChoice& shell_choice() const { return shell_choice_; }
    // The shells installed on this machine, in menu order. Empty on macOS,
    // where sink runs your login shell.
    static std::vector<ShellChoice> installed_shells();

    // `command` as an executable path: as given if it has a '/', else the
    // first match on PATH, in Homebrew's folders, or among /etc/shells.
    // Empty if there's none -- a Mac app started from Finder has a short
    // PATH, which is why the extra places are searched.
    static std::string find_program(const std::string& command);

    // Called from a reader thread whenever new output lands, so the main
    // thread can wake and answer a query without waiting for the next frame.
    // Must be cheap and thread-safe (sink's signals a semaphore). Set once,
    // before any shell is spawned.
    static void set_output_notify(void (*notify)()) { output_notify_ = notify; }

    // The program spawn() started, by name ("powershell", "cmd", "wsl"):
    // the tab's title on Windows until the shell sets one, since PowerShell
    // and cmd never do. Empty on macOS, where shells title their own tabs.
    const std::string& program_name() const { return program_name_; }

private:
    std::string program_name_;
    ShellChoice shell_choice_;
    static void (*output_notify_)();
    static bool shell_integration_enabled_;
    static ShellSettings shell_settings_;
#if defined(_WIN32)
    // ConPTY (pty_bridge_win.cpp). HANDLEs, kept as void* so this header
    // doesn't drag <windows.h> into everything that includes it.
    void* pseudo_console_ = nullptr;  // HPCON
    void* input_write_ = nullptr;     // what we write the shell's input to
    void* output_read_ = nullptr;     // what we read its output from (overlapped)
    void* read_event_ = nullptr;      // signalled when an overlapped read completes
    void* stop_event_ = nullptr;      // wakes the reader for shutdown()
    void* job_ = nullptr;             // the shell and everything it starts
    void* process_ = nullptr;
    int cols_ = 0, rows_ = 0;         // as last given to ConPTY
    void* demo_ready_ = nullptr;      // set by the sinkdemo/sinksing stub as it waits
    void* demo_done_ = nullptr;       // set by demo_end(), which lets it go
#else
    int master_fd_ = -1;
    pid_t child_pid_ = -1;
#endif
    std::atomic<bool> running_{false};
    std::thread read_thread_;

    // Output accumulated by read_loop(), drained once a frame by read_pending().
    //
    // A vector appended to in bulk, not a std::queue<char> pushed and popped a
    // byte at a time as this used to be: that form measured 208 MB/s for the
    // hand-off *alone*, against a parser that runs at ~190 MB/s. Simply moving
    // bytes between the two threads cost about as much as parsing them, and
    // neither sink_bench (headless, starts after the pty) nor render_bench
    // could see it.
    std::mutex buffer_mutex_;
    std::function<void(const char*, size_t)> output_handler_;
    // Serialises writes, so a reply from the reader thread can't land in the
    // middle of a paste the main thread is writing.
    std::mutex write_mutex_;
    std::vector<char> read_buffer_;

    // Stop reading once this much is waiting to be parsed. Nothing bounded the
    // buffer before: a command that outpaces the main thread (`yes`, a huge
    // `cat`) grew it for as long as it ran. Leaving the bytes in the pty
    // instead makes the kernel buffer fill and the child block in write(),
    // which is the backpressure a terminal is supposed to apply. At ~190 MB/s
    // this is a few frames' worth of backlog.
    static constexpr size_t kMaxPendingBytes = 4u << 20;

    void read_loop();
};
