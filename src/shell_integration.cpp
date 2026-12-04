#include "shell_integration.hpp"
#include "private_files.hpp"

#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace shell_integration {
namespace {

struct ShellScript {
    const char* path;      // relative to the install directory
    const char* content;
};
#include "shell_integration_scripts.inc"

// What sink adds to bash's PROMPT_COMMAND. sink.bash matches this exact text
// to take it back out, so the two must agree.
constexpr const char* kBashLoader = "builtin source \"$SINK_BASH_INTEGRATION\"";

std::string basename_of(const std::string& path) {
#if defined(_WIN32)
    // C:\Program Files\Git\bin\bash.exe -> bash
    size_t slash = path.find_last_of("/\\");
    std::string name = slash == std::string::npos ? path : path.substr(slash + 1);
    if (name.size() > 4 && _stricmp(name.c_str() + name.size() - 4, ".exe") == 0) name.resize(name.size() - 4);
    for (char& c : name) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    return name;
#else
    size_t slash = path.find_last_of('/');
    return slash == std::string::npos ? path : path.substr(slash + 1);
#endif
}

const char* script_text(const char* path) {
    for (const ShellScript& script : kShellScripts) {
        if (std::strcmp(script.path, path) == 0) return script.content;
    }
    return "";
}

// What PowerShell's -EncodedCommand takes: the text as UTF-16LE, in base64.
std::string encoded_command(const std::string& utf8) {
    std::string bytes;
    auto unit = [&](uint32_t u) { bytes += static_cast<char>(u & 0xFF); bytes += static_cast<char>(u >> 8); };
    for (size_t i = 0; i < utf8.size();) {
        const unsigned char c = static_cast<unsigned char>(utf8[i]);
        const int len = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 1;
        uint32_t cp = len == 1 ? c : c & (0x7F >> len);
        for (int k = 1; k < len && i + k < utf8.size(); ++k) cp = (cp << 6) | (utf8[i + k] & 0x3F);
        i += static_cast<size_t>(len);
        if (cp >= 0x10000) {
            cp -= 0x10000;
            unit(0xD800 + (cp >> 10));
            unit(0xDC00 + (cp & 0x3FF));
        } else {
            unit(cp);
        }
    }
    static const char* kTable = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    for (size_t i = 0; i < bytes.size(); i += 3) {
        const uint32_t b0 = static_cast<unsigned char>(bytes[i]);
        const uint32_t b1 = i + 1 < bytes.size() ? static_cast<unsigned char>(bytes[i + 1]) : 0;
        const uint32_t b2 = i + 2 < bytes.size() ? static_cast<unsigned char>(bytes[i + 2]) : 0;
        const uint32_t n = (b0 << 16) | (b1 << 8) | b2;
        out += kTable[(n >> 18) & 63];
        out += kTable[(n >> 12) & 63];
        out += i + 1 < bytes.size() ? kTable[(n >> 6) & 63] : '=';
        out += i + 2 < bytes.size() ? kTable[n & 63] : '=';
    }
    return out;
}

} // namespace

std::string install(const std::string& config_root) {
    if (config_root.empty()) return {};
    const std::string dir = config_root + "/shell-integration";
    if (!private_files::ensure_dir(dir) ||
        !private_files::ensure_dir(dir + "/zsh") ||
        !private_files::ensure_dir(dir + "/bash") ||
        !private_files::ensure_dir(dir + "/powershell")) {
        return {};
    }
    // Rewritten every launch, so the scripts always match this build. 0600:
    // they are sourced, never executed.
    for (const ShellScript& script : kShellScripts) {
        if (!private_files::write_file(dir + "/" + script.path, script.content, 0600)) return {};
    }
    return dir;
}

Launch plan(const std::string& shell, const std::string& dir, bool login,
            const std::vector<std::string>& args,
            const std::vector<std::pair<std::string, std::string>>& env) {
    Launch launch;
    launch.argv = { shell };
    if (login) launch.argv.push_back("-l");
    launch.argv.insert(launch.argv.end(), args.begin(), args.end());
    if (dir.empty()) return launch;

    // [shell.env] first, then what sink itself was started with.
    auto lookup = [&](const char* name) -> const char* {
        for (const auto& kv : env) {
            if (kv.first == name) return kv.second.c_str();
        }
        return getenv(name);
    };

    const std::string name = basename_of(shell);
    if (name == "zsh") {
        // zsh reads $ZDOTDIR/.zshenv first; pointing ZDOTDIR at the
        // integration makes that its bootstrap, which puts ZDOTDIR back
        // before anything of yours runs. What to put back travels in
        // SINK_ZSH_ZDOTDIR -- absent meaning ZDOTDIR wasn't set at all.
        launch.set.push_back({ "ZDOTDIR", dir + "/zsh" });
        launch.set.push_back({ "SINK_SHELL_INTEGRATION_DIR", dir });
        if (const char* orig = lookup("ZDOTDIR")) {
            launch.set.push_back({ "SINK_ZSH_ZDOTDIR", orig });
        } else {
            launch.unset.push_back("SINK_ZSH_ZDOTDIR");
        }
    } else if (name == "bash") {
        // bash starts as a plain login shell, its startup untouched. The
        // integration loads from PROMPT_COMMAND, just before the first
        // prompt, and takes its loader back out (see sink.bash). Starting it
        // in POSIX mode with ENV, as some terminals do, needs sink to replay
        // bash's startup order itself -- and bash 3.2, macOS's own, ignores
        // ENV in a login shell, leaving POSIX mode on and the integration
        // unloaded.
        launch.set.push_back({ "SINK_BASH_INTEGRATION", dir + "/bash/sink.bash" });
        std::string prompt_command = kBashLoader;
        if (const char* orig = lookup("PROMPT_COMMAND"); orig && *orig) {
            prompt_command = std::string(orig) + "\n" + kBashLoader;
        }
        launch.set.push_back({ "PROMPT_COMMAND", prompt_command });
    } else if ((name == "pwsh" || name == "powershell") && args.empty()) {
        // PowerShell runs a -NoExit command after your profile; as a command
        // rather than a script file, the execution policy doesn't stop it.
        // Not when [shell] args are given: they may have a -Command of
        // their own.
        launch.argv.push_back("-NoExit");
        launch.argv.push_back("-EncodedCommand");
        launch.argv.push_back(encoded_command(script_text("powershell/sink.ps1")));
    }
#if defined(_WIN32)
    else if (name == "cmd") {
        // cmd has no hooks, only its PROMPT, which can print an escape ($E)
        // and the path ($P) but not a URL: the directory goes as ConEmu's
        // OSC 9;9, which sink reads too. Wrapped round your own PROMPT when
        // you have one. Each ends in a BEL, there as itself since PROMPT has
        // no code for one: ConPTY drops the backslash from the other ending,
        // ESC \, and the ESC left over would start a sequence of its own.
        const char* orig = lookup("PROMPT");
        const std::string yours = orig && *orig ? orig : "$P$G";
        launch.set.push_back({ "PROMPT", "$E]9;9;$P\a$E]133;A\a" + yours + "$E]133;B\a" });
    } else if (name == "wsl") {
        // The shell inside is bash or zsh (wsl starts your default); both
        // integrations go in, through WSLENV, which carries Windows
        // variables into Linux (/p: as Linux paths). Each shell takes its
        // own and ignores the other's.
        launch.set.push_back({ "SINK_BASH_INTEGRATION", dir + "/bash/sink.bash" });
        launch.set.push_back({ "PROMPT_COMMAND", kBashLoader });
        launch.set.push_back({ "ZDOTDIR", dir + "/zsh" });
        launch.set.push_back({ "SINK_SHELL_INTEGRATION_DIR", dir });
        launch.unset.push_back("SINK_ZSH_ZDOTDIR");
        // SINK_DEMO_EVENTS goes in and back out again, to the sinkdemo and
        // sinksing stubs (PTYBridge::demo_end).
        std::string wslenv =
            "SINK_BASH_INTEGRATION/p:PROMPT_COMMAND:ZDOTDIR/p:SINK_SHELL_INTEGRATION_DIR/p:SINK_DEMO_EVENTS";
        if (const char* orig = lookup("WSLENV"); orig && *orig) wslenv = std::string(orig) + ":" + wslenv;
        launch.set.push_back({ "WSLENV", wslenv });
    }
#endif
    return launch;
}

} // namespace shell_integration
