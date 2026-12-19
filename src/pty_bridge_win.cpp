// PTYBridge on Windows, through ConPTY (Windows 10 1809 and later).
//
// The POSIX version (pty_bridge.cpp) forks a child onto a pty. Here the
// pieces map like this:
//
//   pty master fd        -> two named pipes, one each way, joined to a
//                           pseudoconsole (conpty(): Microsoft's own ConPTY, or
//                           Windows' built-in CreatePseudoConsole)
//   poll() with 100ms    -> an overlapped ReadFile and a 100ms wait, so the
//                           output handler still gets its idle ticks
//   O_NONBLOCK           -> PIPE_NOWAIT on our end of the input pipe, which
//                           likewise writes what fits and returns
//   setpgid + kill(-pid) -> a job object: TerminateJobObject ends the shell and
//                           everything it started, and KILL_ON_JOB_CLOSE does
//                           the same if sink itself dies
//   TIOCSWINSZ           -> ResizePseudoConsole (no pixel size: ConPTY has
//                           none to give, see docs/windows-port.md)
//   EOF on the master    -> the shell's process handle signalling: conhost
//                           keeps the output pipe open after the shell exits,
//                           so its exit is watched for directly

#include "pty_bridge.hpp"
#include "private_files.hpp"
#include "shell_integration.hpp"
#include "win_util.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cwctype>
#include <map>
#include <random>
#include <vector>

namespace {

std::string own_executable() {
    std::wstring buf(MAX_PATH, L'\0');
    for (;;) {
        const DWORD n = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (n == 0) return {};
        if (n < buf.size()) { buf.resize(n); break; }
        buf.resize(buf.size() * 2);
    }
    return win::narrow(buf);
}

bool file_exists(const std::string& path) {
    const DWORD attrs = GetFileAttributesW(win::widen(path).c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY);
}

bool dir_exists(const std::string& path) {
    const DWORD attrs = GetFileAttributesW(win::widen(path).c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY);
}

std::string lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// Whether `to` is already a copy of `from`: same size, written no earlier.
bool same_copy(const std::wstring& from, const std::wstring& to) {
    WIN32_FILE_ATTRIBUTE_DATA a{}, b{};
    if (!GetFileAttributesExW(from.c_str(), GetFileExInfoStandard, &a) ||
        !GetFileAttributesExW(to.c_str(), GetFileExInfoStandard, &b)) {
        return false;
    }
    return a.nFileSizeLow == b.nFileSizeLow && a.nFileSizeHigh == b.nFileSizeHigh &&
           CompareFileTime(&b.ftLastWriteTime, &a.ftLastWriteTime) >= 0;
}

// The stub commands (see pty_bridge.cpp's stub_bin_dir for why they exist and
// why the directory is vetted): sinkview.exe from beside sink.exe, copied as
// sinkview.exe, sinkdemo.exe and sinksing.exe (src/sinkview_main.cpp), which
// every shell runs by bare name, Git Bash included. Without it, batch files,
// which PowerShell and cmd run by bare name through PATHEXT.
const std::string& stub_bin_dir() {
    static const std::string dir = [] () -> std::string {
        std::string root = private_files::config_root();
        if (root.empty()) return {};
        std::string path = root + "/bin";
        if (!private_files::ensure_dir(path)) return {};
        const std::string self = own_executable();
        const std::wstring viewer = win::widen(self.substr(0, self.find_last_of('\\')) + "\\sinkview.exe");
        const std::wstring wpath = win::widen(path);
        if (!self.empty() && file_exists(win::narrow(viewer))) {
            for (const wchar_t* name : { L"sinkview", L"sinkdemo", L"sinksing" }) {
                const std::wstring exe = wpath + L"\\" + name + L".exe";
                // A copy that's running can't be replaced; it's still a
                // working stub, so that's not worth giving up the rest for.
                if (!same_copy(viewer, exe)) CopyFileW(viewer.c_str(), exe.c_str(), FALSE);
                DeleteFileW((wpath + L"\\" + name + L".cmd").c_str());  // the old stubs, which PATHEXT would find first
            }
            return path;
        }
        static const char kStub[] = "@exit /b 0\r\n";
        if (!private_files::write_file(path + "/sinkdemo.cmd", kStub, 0700)) return {};
        if (!private_files::write_file(path + "/sinksing.cmd", kStub, 0700)) return {};
        if (!self.empty()) {
            const std::string view = "@\"" + self + "\" --view %*\r\n";
            private_files::write_file(path + "/sinkview.cmd", view, 0700);
        }
        return path;
    }();
    return dir;
}

// The pseudoconsole functions: Microsoft's own ConPTY (conpty.dll, with the
// OpenConsole.exe it starts) when it's beside sink.exe, as
// vendor/build_windows_deps.sh puts it; Windows' built-in one otherwise.
// The built-in one on Windows 10 re-renders what programs print: it drops
// sequences it doesn't know (sixel, kitty graphics) and sends the ones it
// passes on (OSC 133 prompt marks, OSC 7) ahead of the text around them.
// SINK_CONPTY=inbox uses the built-in one regardless, to compare.
struct ConPty {
    HRESULT(WINAPI* create)(COORD, HANDLE, HANDLE, DWORD, HPCON*) = CreatePseudoConsole;
    HRESULT(WINAPI* resize)(HPCON, COORD) = ResizePseudoConsole;
    void(WINAPI* close)(HPCON) = ClosePseudoConsole;
    bool bundled = false;
};

const ConPty& conpty() {
    static const ConPty api = [] {
        ConPty a;
        std::string mode;
        if (win::get_env(L"SINK_CONPTY", mode) && lower(mode) == "inbox") return a;
        std::string dir = own_executable();
        dir = dir.substr(0, dir.find_last_of('\\'));
        HMODULE dll = LoadLibraryExW(win::widen(dir + "\\conpty.dll").c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!dll) return a;
        auto create = reinterpret_cast<decltype(a.create)>(GetProcAddress(dll, "ConptyCreatePseudoConsole"));
        auto resize = reinterpret_cast<decltype(a.resize)>(GetProcAddress(dll, "ConptyResizePseudoConsole"));
        auto close = reinterpret_cast<decltype(a.close)>(GetProcAddress(dll, "ConptyClosePseudoConsole"));
        if (!create || !resize || !close || !file_exists(dir + "\\OpenConsole.exe")) return a;
        a.create = create;
        a.resize = resize;
        a.close = close;
        a.bundled = true;
        return a;
    }();
    return api;
}

const std::string& integration_dir() {
    static const std::string dir = shell_integration::install(private_files::config_root());
    return dir;
}

// One argument quoted the way CommandLineToArgvW and the MSVC runtime read it
// back: wrapped in quotes when it needs them, with backslashes doubled only
// where they precede a quote.
void append_quoted(std::wstring& cmd, const std::wstring& arg) {
    if (!cmd.empty()) cmd += L' ';
    if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring::npos) {
        cmd += arg;
        return;
    }
    cmd += L'"';
    for (size_t i = 0; ; ++i) {
        size_t backslashes = 0;
        while (i < arg.size() && arg[i] == L'\\') { ++i; ++backslashes; }
        if (i == arg.size()) {
            cmd.append(backslashes * 2, L'\\');
            break;
        }
        if (arg[i] == L'"') {
            cmd.append(backslashes * 2 + 1, L'\\');
        } else {
            cmd.append(backslashes, L'\\');
        }
        cmd += arg[i];
    }
    cmd += L'"';
}

// The environment for the child: sink's own, with `changes` applied (an empty
// optional value unsets). Windows variable names are case-insensitive.
struct CaseInsensitive {
    bool operator()(const std::wstring& a, const std::wstring& b) const {
        return _wcsicmp(a.c_str(), b.c_str()) < 0;
    }
};
using EnvMap = std::map<std::wstring, std::wstring, CaseInsensitive>;

EnvMap current_environment() {
    EnvMap env;
    wchar_t* block = GetEnvironmentStringsW();
    if (!block) return env;
    for (const wchar_t* p = block; *p; p += wcslen(p) + 1) {
        const std::wstring entry = p;
        // Skip the first character in the search: the hidden per-drive
        // current directory entries look like "=C:=C:\path".
        const size_t eq = entry.find(L'=', 1);
        if (eq == std::wstring::npos) continue;
        env[entry.substr(0, eq)] = entry.substr(eq + 1);
    }
    FreeEnvironmentStringsW(block);
    return env;
}

std::wstring environment_block(const EnvMap& env) {
    std::wstring block;
    for (const auto& [name, value] : env) {
        block += name;
        block += L'=';
        block += value;
        block += L'\0';
    }
    block += L'\0';
    return block;
}

// A uniquely named pipe pair: `server` is ours, `client` goes to ConPTY.
// FILE_FLAG_FIRST_PIPE_INSTANCE means that if anything else got to the name
// first we fail rather than share it; the default security descriptor limits
// the pipe to this user, SYSTEM and Administrators.
bool make_pipe(bool inbound_to_us, bool overlapped, win::Handle& server, win::Handle& client) {
    static std::atomic<unsigned> counter{0};
    static const unsigned long long nonce = std::random_device{}() * 0x100000000ull ^ std::random_device{}();
    wchar_t name[128];
    swprintf(name, 128, L"\\\\.\\pipe\\sink-%lu-%llx-%u", GetCurrentProcessId(), nonce, counter++);

    const DWORD direction = inbound_to_us ? PIPE_ACCESS_INBOUND : PIPE_ACCESS_OUTBOUND;
    server = win::Handle(CreateNamedPipeW(
        name, direction | FILE_FLAG_FIRST_PIPE_INSTANCE | (overlapped ? FILE_FLAG_OVERLAPPED : 0),
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
        1, 128 * 1024, 128 * 1024, 0, nullptr));
    if (!server) return false;
    client = win::Handle(CreateFileW(name, inbound_to_us ? GENERIC_WRITE : GENERIC_READ, 0, nullptr,
                                     OPEN_EXISTING, 0, nullptr));
    return static_cast<bool>(client);
}

// Shells that don't take -l. The rest of shell_integration::plan's argv still
// applies to them.
bool is_windows_native_shell(const std::string& path) {
    std::string name = lower(path);
    const size_t slash = name.find_last_of("/\\");
    if (slash != std::string::npos) name = name.substr(slash + 1);
    if (name.size() > 4 && name.compare(name.size() - 4, 4, ".exe") == 0) name.resize(name.size() - 4);
    return name == "pwsh" || name == "powershell" || name == "cmd" || name == "wsl";
}

// PowerShell 7 when it's installed, otherwise the Windows PowerShell every
// Windows 10 and 11 has.
std::string default_shell() {
    std::string pwsh = PTYBridge::find_program("pwsh");
    if (!pwsh.empty()) return pwsh;
    std::string root;
    if (!win::get_env(L"SystemRoot", root)) root = "C:\\Windows";
    return root + "\\System32\\WindowsPowerShell\\v1.0\\powershell.exe";
}

std::string home_dir() {
    std::string home;
    if (win::get_env(L"USERPROFILE", home) && !home.empty()) return home;
    return {};
}

} // namespace

bool PTYBridge::shell_integration_enabled_ = true;
PTYBridge::ShellSettings PTYBridge::shell_settings_;
void (*PTYBridge::output_notify_)() = nullptr;

std::string PTYBridge::find_program(const std::string& command) {
    if (command.empty()) return {};

    // The extensions to try when `command` has none: PATHEXT, which is what
    // cmd and PowerShell use too.
    std::vector<std::string> exts = { "" };
    const size_t dot = command.find_last_of('.');
    const size_t sep = command.find_last_of("/\\");
    const bool has_ext = dot != std::string::npos && (sep == std::string::npos || dot > sep);
    if (!has_ext) {
        std::string pathext;
        if (!win::get_env(L"PATHEXT", pathext) || pathext.empty()) pathext = ".COM;.EXE;.BAT;.CMD";
        exts.clear();
        for (size_t start = 0, end; start <= pathext.size(); start = end + 1) {
            end = pathext.find(';', start);
            if (end == std::string::npos) end = pathext.size();
            if (end > start) exts.push_back(lower(pathext.substr(start, end - start)));
        }
    }
    auto try_path = [&](const std::string& base) -> std::string {
        for (const std::string& ext : exts) {
            if (file_exists(base + ext)) return base + ext;
        }
        return {};
    };

    if (sep != std::string::npos || (command.size() > 1 && command[1] == ':')) {
        return try_path(command);
    }
    std::vector<std::string> dirs;
    std::string path;
    if (win::get_env(L"PATH", path)) {
        for (size_t start = 0, end; start <= path.size(); start = end + 1) {
            end = path.find(';', start);
            if (end == std::string::npos) end = path.size();
            if (end > start) dirs.push_back(path.substr(start, end - start));
        }
    }
    // Where the shells sink supports install themselves, for when they aren't
    // on PATH (Git for Windows leaves bash off it by default). The Windows
    // counterpart of the Homebrew folders the macOS version adds.
    std::string program_files;
    if (!win::get_env(L"ProgramFiles", program_files)) program_files = "C:\\Program Files";
    dirs.push_back(program_files + "\\PowerShell\\7");
    dirs.push_back(program_files + "\\Git\\bin");
    for (const std::string& dir : dirs) {
        std::string found = try_path(dir + "\\" + command);
        if (!found.empty()) return found;
    }
    return {};
}

std::vector<PTYBridge::ShellChoice> PTYBridge::installed_shells() {
    std::vector<ShellChoice> shells;
    std::string root;
    if (!win::get_env(L"SystemRoot", root)) root = "C:\\Windows";
    const std::string system32 = root + "\\System32";

    const std::string pwsh = find_program("pwsh");
    if (!pwsh.empty()) shells.push_back({ "PowerShell", pwsh, {} });
    const std::string powershell = system32 + "\\WindowsPowerShell\\v1.0\\powershell.exe";
    if (file_exists(powershell)) shells.push_back({ "Windows PowerShell", powershell, {} });
    if (file_exists(system32 + "\\cmd.exe")) shells.push_back({ "Command Prompt", system32 + "\\cmd.exe", {} });

    // Git Bash: bash.exe in Git for Windows' bin. Not "bash" on PATH, which
    // is often System32's, WSL's launcher. Git installs for all users or
    // for one, and its cmd folder is what goes on PATH.
    {
        std::vector<std::string> roots;
        std::string dir;
        if (win::get_env(L"ProgramFiles", dir)) roots.push_back(dir + "\\Git");
        if (win::get_env(L"LOCALAPPDATA", dir)) roots.push_back(dir + "\\Programs\\Git");
        const std::string git = find_program("git");
        if (!git.empty()) {
            // ...\Git\cmd\git.exe -> ...\Git
            const size_t cmd = git.find_last_of('\\');
            const size_t up = cmd == std::string::npos ? std::string::npos : git.find_last_of('\\', cmd - 1);
            if (up != std::string::npos) roots.push_back(git.substr(0, up));
        }
        for (const std::string& r : roots) {
            if (file_exists(r + "\\bin\\bash.exe")) {
                shells.push_back({ "Git Bash", r + "\\bin\\bash.exe", {} });
                break;
            }
        }
    }

    // WSL: each installed distribution, by the name `wsl -d` takes, as WSL
    // registers them for this user. Docker Desktop's own aren't shells.
    const std::string wsl = system32 + "\\wsl.exe";
    HKEY lxss = nullptr;
    if (file_exists(wsl) &&
        RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Lxss", 0, KEY_READ,
                      &lxss) == ERROR_SUCCESS) {
        wchar_t key[256];
        for (DWORD i = 0;; ++i) {
            DWORD key_len = 256;
            if (RegEnumKeyExW(lxss, i, key, &key_len, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) break;
            wchar_t name[256];
            DWORD size = sizeof(name);
            if (RegGetValueW(lxss, key, L"DistributionName", RRF_RT_REG_SZ, nullptr, name, &size) != ERROR_SUCCESS) {
                continue;
            }
            const std::string distro = win::narrow(name);
            if (distro.empty() || lower(distro).rfind("docker-desktop", 0) == 0) continue;
            shells.push_back({ distro, wsl, { "-d", distro } });
        }
        RegCloseKey(lxss);
    }
    return shells;
}

PTYBridge::PTYBridge() {}

PTYBridge::~PTYBridge() {
    shutdown();
}

bool PTYBridge::spawn(int cols, int rows, const std::string& cwd, int /*cell_px_w*/, int /*cell_px_h*/) {
    const std::string& stub_bin = stub_bin_dir();

    std::string shell = default_shell();
    ShellSettings settings = shell_settings_;
    if (!shell_choice_.path.empty() && file_exists(shell_choice_.path)) {
        shell = shell_choice_.path;
        settings.args = shell_choice_.args;
    } else if (!settings.command.empty()) {
        const std::string program = find_program(settings.command);
        if (!program.empty()) {
            shell = program;
        } else {
            fprintf(stderr, "sink: [shell] command \"%s\" not found; starting %s\n",
                    settings.command.c_str(), shell.c_str());
        }
    }
    const bool login = settings.login && !is_windows_native_shell(shell);
    {
        // C:\Program Files\PowerShell\7\pwsh.exe -> pwsh
        std::string name = shell.substr(shell.find_last_of("\\/") == std::string::npos ? 0 : shell.find_last_of("\\/") + 1);
        if (name.size() > 4 && lower(name.substr(name.size() - 4)) == ".exe") name.resize(name.size() - 4);
        program_name_ = name;
    }
    const shell_integration::Launch launch =
        shell_integration::plan(shell, shell_integration_enabled_ ? integration_dir() : std::string(),
                                login, settings.args, settings.env);

    // ---- environment
    EnvMap env = current_environment();
    env[L"TERM"] = L"xterm-256color";
    env[L"LANG"] = L"en_US.UTF-8";
    env[L"LC_ALL"] = L"en_US.UTF-8";
    env[L"TERM_PROGRAM"] = L"sink";
    env[L"COLORTERM"] = L"truecolor"; // 24-bit colour; see pty_bridge.cpp
    env[L"TERM_PROGRAM_VERSION"] = win::widen(SINK_VERSION);
    {
        // The sinkdemo/sinksing stub's handshake (demo_end): two events,
        // named from this base, which the stub finds in its environment.
        static std::atomic<unsigned> demo_counter{0};
        const std::wstring base = L"Local\\sink-demo-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
                                  std::to_wstring(demo_counter.fetch_add(1));
        if (demo_ready_) CloseHandle(demo_ready_);
        if (demo_done_) CloseHandle(demo_done_);
        demo_ready_ = CreateEventW(nullptr, TRUE, FALSE, (base + L"-ready").c_str());
        demo_done_ = CreateEventW(nullptr, TRUE, FALSE, (base + L"-done").c_str());
        if (demo_ready_ && demo_done_) env[L"SINK_DEMO_EVENTS"] = base;
    }
    if (!stub_bin.empty()) {
        std::wstring dir = win::widen(stub_bin);
        std::replace(dir.begin(), dir.end(), L'/', L'\\');
        const auto it = env.find(L"PATH");
        env[L"PATH"] = it == env.end() ? dir : dir + L";" + it->second;
    }
    for (const auto& kv : settings.env) env[win::widen(kv.first)] = win::widen(kv.second);
    for (const auto& kv : launch.set) env[win::widen(kv.first)] = win::widen(kv.second);
    for (const auto& key : launch.unset) env.erase(win::widen(key));
    const std::wstring env_block = environment_block(env);

    // ---- working directory: as asked, else [shell] working_directory, else
    // sink's own -- unless that is the system folder or sink's install folder,
    // which is what a launch from the Start menu or Explorer gives (the
    // counterpart of macOS's Finder launching at "/"), in which case home.
    std::string start_dir;
    // cmd can't start in a network path (\\wsl.localhost\..., a WSL tab's
    // directory): it says so and starts in the Windows folder instead.
    const bool unc_ok = program_name_ != "cmd";
    if (!cwd.empty() && dir_exists(cwd) && (unc_ok || cwd.rfind("\\\\", 0) != 0)) {
        start_dir = cwd;
    } else if (!settings.working_directory.empty() && dir_exists(settings.working_directory)) {
        start_dir = settings.working_directory;
    } else {
        wchar_t buf[MAX_PATH];
        const DWORD n = GetCurrentDirectoryW(MAX_PATH, buf);
        std::string current = n > 0 && n < MAX_PATH ? win::narrow(std::wstring(buf, n)) : std::string();
        std::string system_dir;
        if (win::get_env(L"SystemRoot", system_dir)) system_dir += "\\System32";
        std::string exe_dir = own_executable();
        exe_dir = exe_dir.substr(0, exe_dir.find_last_of('\\'));
        const std::string lc = lower(current);
        if (current.empty() || lc == lower(system_dir) || lc == lower(exe_dir)) {
            current = home_dir();
        }
        start_dir = current;
    }

    // ---- pipes and pseudoconsole
    win::Handle in_server, in_client, out_server, out_client;
    if (!make_pipe(/*inbound_to_us=*/false, /*overlapped=*/false, in_server, in_client) ||
        !make_pipe(/*inbound_to_us=*/true, /*overlapped=*/true, out_server, out_client)) {
        fprintf(stderr, "sink: couldn't create the pipes for a console (%lu)\n", GetLastError());
        return false;
    }
    HPCON hpc = nullptr;
    const COORD size = { static_cast<SHORT>(std::max(cols, 1)), static_cast<SHORT>(std::max(rows, 1)) };
    if (FAILED(conpty().create(size, in_client.h, out_client.h, 0, &hpc))) {
        fprintf(stderr, "sink: CreatePseudoConsole failed (%lu)\n", GetLastError());
        return false;
    }
    cols_ = size.X;
    rows_ = size.Y;
    // ConPTY has its own handles to these now.
    in_client.reset();
    out_client.reset();

    // ---- the process, attached to the pseudoconsole and placed in a job
    SIZE_T attr_size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
    std::vector<BYTE> attr_storage(attr_size);
    auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_storage.data());
    if (!InitializeProcThreadAttributeList(attrs, 1, 0, &attr_size) ||
        !UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE, hpc, sizeof(hpc), nullptr, nullptr)) {
        conpty().close(hpc);
        return false;
    }
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    // Null standard handles, so the child takes the pseudoconsole's rather
    // than whatever sink's own were redirected to (a log file, a pipe from
    // the test harness).
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.lpAttributeList = attrs;

    std::wstring cmdline;
    for (const std::string& arg : launch.argv) append_quoted(cmdline, win::widen(arg));

    win::Handle job(CreateJobObjectW(nullptr, nullptr));
    if (job) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(job.h, JobObjectExtendedLimitInformation, &limits, sizeof(limits));
    }

    PROCESS_INFORMATION pi{};
    const std::wstring wdir = win::widen(start_dir);
    const BOOL created = CreateProcessW(
        nullptr, cmdline.data(), nullptr, nullptr, FALSE,
        EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT | CREATE_SUSPENDED,
        const_cast<wchar_t*>(env_block.c_str()), wdir.empty() ? nullptr : wdir.c_str(),
        &si.StartupInfo, &pi);
    DeleteProcThreadAttributeList(attrs);
    if (!created) {
        fprintf(stderr, "sink: couldn't start %s (%lu)\n", shell.c_str(), GetLastError());
        conpty().close(hpc);
        return false;
    }
    if (job) AssignProcessToJobObject(job.h, pi.hProcess);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);

    // A reader that parses also writes replies and must never block doing it
    // (see write_without_waiting): the counterpart of O_NONBLOCK.
    if (output_handler_) {
        DWORD mode = PIPE_READMODE_BYTE | PIPE_NOWAIT;
        SetNamedPipeHandleState(in_server.h, &mode, nullptr, nullptr);
    }

    pseudo_console_ = hpc;
    input_write_ = in_server.release();
    output_read_ = out_server.release();
    job_ = job.release();
    process_ = pi.hProcess;
    read_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    stop_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    running_ = true;
    read_thread_ = std::thread(&PTYBridge::read_loop, this);
    return true;
}

void PTYBridge::shutdown() {
    running_ = false;
    if (stop_event_) SetEvent(stop_event_);
    if (read_thread_.joinable()) read_thread_.join();

    // Our end of the output pipe goes first. ClosePseudoConsole waits for
    // conhost to flush, and before Windows 11 24H2 it blocks forever if
    // nobody is reading what it flushes; with the pipe closed, its writes
    // fail instead.
    if (output_read_) { CloseHandle(output_read_); output_read_ = nullptr; }
    // The shell and everything it started: the job is the process group.
    if (job_) {
        TerminateJobObject(job_, 1);
        CloseHandle(job_);
        job_ = nullptr;
    } else if (process_) {
        TerminateProcess(process_, 1);
    }
    if (pseudo_console_) { conpty().close(static_cast<HPCON>(pseudo_console_)); pseudo_console_ = nullptr; }
    if (input_write_) { CloseHandle(input_write_); input_write_ = nullptr; }
    if (process_) { CloseHandle(process_); process_ = nullptr; }
    if (read_event_) { CloseHandle(read_event_); read_event_ = nullptr; }
    if (stop_event_) { CloseHandle(stop_event_); stop_event_ = nullptr; }
    if (demo_ready_) { CloseHandle(demo_ready_); demo_ready_ = nullptr; }
    if (demo_done_) { CloseHandle(demo_done_); demo_done_ = nullptr; }
}

void PTYBridge::resize_pty(int cols, int rows, int /*cell_px_w*/, int /*cell_px_h*/) {
    if (!pseudo_console_) return;
    const COORD size = { static_cast<SHORT>(std::max(cols, 1)), static_cast<SHORT>(std::max(rows, 1)) };
    cols_ = size.X;
    rows_ = size.Y;
    conpty().resize(static_cast<HPCON>(pseudo_console_), size);
}

void PTYBridge::demo_begin() {
    if (demo_ready_) ResetEvent(demo_ready_);
    if (demo_done_) ResetEvent(demo_done_);
}

bool PTYBridge::demo_end() {
    if (!pseudo_console_ || !demo_done_) return false;
    // The stub starts as the shell runs the line; a song that only prints
    // its usage ends before that, so give it a moment. A shell without the
    // stub (WSL runs only sinkdemo.exe by that name) costs the wait.
    const bool waiting = WaitForSingleObject(demo_ready_, 1000) == WAIT_OBJECT_0;
    // ConPTY asks the terminal where the cursor is after a resize (DSR), so
    // a row taller and back has it take sink's; the reply goes from the
    // pane's reader, which needs a moment.
    if (rows_ > 0) {
        const HPCON hpc = static_cast<HPCON>(pseudo_console_);
        conpty().resize(hpc, { static_cast<SHORT>(cols_), static_cast<SHORT>(rows_ + 1) });
        conpty().resize(hpc, { static_cast<SHORT>(cols_), static_cast<SHORT>(rows_) });
        Sleep(150);
    }
    SetEvent(demo_done_);
    return waiting;
}

bool PTYBridge::write_to_pty(const char* data, size_t size) {
    if (!input_write_) return false;
    std::lock_guard<std::mutex> lock(write_mutex_);
    size_t total = 0;
    while (total < size) {
        DWORD wrote = 0;
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(size - total, 64 * 1024));
        if (!WriteFile(input_write_, data + total, chunk, &wrote, nullptr)) return false;
        if (wrote == 0) {
            // PIPE_NOWAIT and the pipe is full: the EAGAIN case.
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        total += wrote;
    }
    return true;
}

void PTYBridge::read_pending(std::vector<char>& out) {
    out.clear();
    std::lock_guard<std::mutex> lock(buffer_mutex_);
    out.swap(read_buffer_);
}

size_t PTYBridge::write_without_waiting(const char* data, size_t size) {
    if (!input_write_ || size == 0) return 0;
    std::unique_lock<std::mutex> lock(write_mutex_, std::try_to_lock);
    if (!lock.owns_lock()) return 0;
    size_t sent = 0;
    while (sent < size) {
        DWORD wrote = 0;
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(size - sent, 64 * 1024));
        if (!WriteFile(input_write_, data + sent, chunk, &wrote, nullptr) || wrote == 0) break;
        sent += wrote;
    }
    return sent;
}

void PTYBridge::read_loop() {
    // The counterpart of the macOS reader's QOS_CLASS_USER_INTERACTIVE: a
    // reader that parses answers the terminal's queries, so it shouldn't wait
    // behind video decoding for a core.
    if (output_handler_) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);

    std::vector<char> buffer(64 * 1024);
    bool shell_exited = false;

    auto deliver = [&](DWORD n) {
        if (n == 0) return;
        if (output_handler_) {
            output_handler_(buffer.data(), n);
        } else {
            {
                std::lock_guard<std::mutex> lock(buffer_mutex_);
                read_buffer_.insert(read_buffer_.end(), buffer.data(), buffer.data() + n);
            }
            if (output_notify_) output_notify_();
        }
    };

    while (running_) {
        // Backpressure, as on macOS: leave the bytes in the pipe and conhost
        // stops reading from the shell until read_pending() catches up.
        size_t pending = 0;
        {
            std::lock_guard<std::mutex> lock(buffer_mutex_);
            pending = read_buffer_.size();
        }
        if (pending >= kMaxPendingBytes) {
            if (WaitForSingleObject(stop_event_, 2) == WAIT_OBJECT_0) break;
            continue;
        }

        OVERLAPPED ov{};
        ov.hEvent = read_event_;
        ResetEvent(read_event_);
        DWORD n = 0;
        if (ReadFile(output_read_, buffer.data(), static_cast<DWORD>(buffer.size()), &n, &ov)) {
            deliver(n);
            continue;
        }
        if (GetLastError() != ERROR_IO_PENDING) break;  // broken pipe: conhost is gone

        // Wait for the read, a stop, or the shell exiting, waking every
        // 100ms with nothing so the handler can act on time passing.
        bool stop = false, completed = false;
        while (!completed && !stop) {
            HANDLE waits[3] = { read_event_, stop_event_, process_ };
            const DWORD count = shell_exited ? 2 : 3;
            // Once the shell has gone, whatever conhost still holds arrives
            // promptly; a quiet 100ms means it's all been read.
            const DWORD r = WaitForMultipleObjects(count, waits, FALSE, 100);
            if (r == WAIT_OBJECT_0) {
                completed = true;
            } else if (r == WAIT_OBJECT_0 + 1) {
                stop = true;
            } else if (r == WAIT_OBJECT_0 + 2) {
                shell_exited = true;
            } else if (r == WAIT_TIMEOUT) {
                if (shell_exited) stop = true;
                else if (output_handler_) output_handler_(nullptr, 0);
            } else {
                stop = true;
            }
        }
        if (stop) {
            CancelIoEx(output_read_, &ov);
            GetOverlappedResult(output_read_, &ov, &n, TRUE);
            break;
        }
        if (!GetOverlappedResult(output_read_, &ov, &n, FALSE)) break;
        deliver(n);
    }
    running_ = false;
}
