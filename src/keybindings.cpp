#include "keybindings.hpp"

#include <algorithm>
#include <cctype>

namespace keybindings {

// Each action's default keys on macOS, then on Windows and Linux. Those
// follow Windows Terminal: Ctrl+Shift for the terminal's own commands, since
// Ctrl alone belongs to the shell (Ctrl+C, Ctrl+W, Ctrl+D...); Ctrl for the
// text size and Settings, which shells don't use; Alt+arrows for panes;
// Ctrl+Alt+number and Ctrl+Tab for tabs. Konsole and GNOME Terminal use the
// same Ctrl+Shift keys, and none of them is one of KDE's or GNOME's own.
#if defined(_WIN32) || defined(__linux__)
#define KEYS(mac, win) win
#else
#define KEYS(mac, win) mac
#endif

const std::vector<Action>& actions() {
    static const std::vector<Action> a = {
        { "new_window",        KEYS("cmd+n", "ctrl+shift+n"),            "Open a new window." },
        { "new_tab",           KEYS("cmd+t", "ctrl+shift+t"),            "Open a new tab." },
        { "close_pane",        KEYS("cmd+w cmd+shift+w", "ctrl+shift+w"), "Close the pane -- and the tab, when it's the only pane." },
        { "close_tab",         KEYS("opt+cmd+w", "ctrl+alt+shift+w"),    "Close the tab (or window), with all its panes." },
        { "settings",          KEYS("cmd+,", "ctrl+,"),                  "Open Settings." },
        { "print",             KEYS("cmd+p", "ctrl+shift+p"),            "Print the terminal's text." },
        { "cut",               KEYS("cmd+x", "ctrl+shift+x"),            "Cut the selection (where it's editable)." },
        { "copy",              KEYS("cmd+c", "ctrl+shift+c"),            "Copy the selection." },
        { "paste",             KEYS("cmd+v", "ctrl+shift+v"),            "Paste." },
        { "select_all",        KEYS("cmd+a", "ctrl+shift+a"),            "Select everything." },
        { "find",              KEYS("cmd+f", "ctrl+shift+f"),            "Show or hide the find bar." },
        { "clear_screen",      KEYS("cmd+k", "ctrl+shift+k"),            "Clear the screen and scrollback." },
        { "font_bigger",       KEYS("cmd+=", "ctrl+="),                  "Make the text bigger in this window." },
        { "font_smaller",      KEYS("cmd+-", "ctrl+-"),                  "Make the text smaller in this window." },
        { "font_default",      KEYS("cmd+0", "ctrl+0"),                  "Return to the preset's font_size." },
        { "previous_prompt",   KEYS("cmd+up", "ctrl+shift+up"),          "Scroll to the prompt above (needs shell integration)." },
        { "next_prompt",       KEYS("cmd+down", "ctrl+shift+down"),      "Scroll to the prompt below." },
        { "split_right",       KEYS("cmd+d", "alt+shift+="),             "Split the pane, the new one on the right." },
        { "split_down",        KEYS("cmd+shift+d", "alt+shift+-"),       "Split the pane, the new one below." },
        { "select_pane_left",  KEYS("opt+cmd+left", "alt+left"),         "Move to the pane on the left." },
        { "select_pane_right", KEYS("opt+cmd+right", "alt+right"),       "Move to the pane on the right." },
        { "select_pane_up",    KEYS("opt+cmd+up", "alt+up"),             "Move to the pane above." },
        { "select_pane_down",  KEYS("opt+cmd+down", "alt+down"),         "Move to the pane below." },
        { "next_pane",         KEYS("cmd+]", "ctrl+shift+]"),            "Move to the next pane." },
        { "previous_pane",     KEYS("cmd+[", "ctrl+shift+["),            "Move to the previous pane." },
        { "zoom_pane",         KEYS("cmd+shift+return", "ctrl+shift+return"), "Zoom the pane to fill the window, or back." },
        // macOS has its own, ctrl+cmd+f, from the system.
        { "full_screen",       KEYS("", "f11"),                          "Fill the screen with the window, or go back." },
        { "broadcast_input",   "",                                       "Type into every pane at once, or stop." },
        // macOS's Window menu has these already, on ctrl+tab.
        { "next_tab",          KEYS("", "ctrl+tab"),                     "Show the next tab." },
        { "previous_tab",      KEYS("", "ctrl+shift+tab"),               "Show the previous tab." },
        { "select_tab_1",      KEYS("cmd+1", "ctrl+alt+1"),              "Show the first tab." },
        { "select_tab_2",      KEYS("cmd+2", "ctrl+alt+2"),              "Show the second tab." },
        { "select_tab_3",      KEYS("cmd+3", "ctrl+alt+3"),              "Show the third tab." },
        { "select_tab_4",      KEYS("cmd+4", "ctrl+alt+4"),              "Show the fourth tab." },
        { "select_tab_5",      KEYS("cmd+5", "ctrl+alt+5"),              "Show the fifth tab." },
        { "select_tab_6",      KEYS("cmd+6", "ctrl+alt+6"),              "Show the sixth tab." },
        { "select_tab_7",      KEYS("cmd+7", "ctrl+alt+7"),              "Show the seventh tab." },
        { "select_tab_8",      KEYS("cmd+8", "ctrl+alt+8"),              "Show the eighth tab." },
        { "select_last_tab",   KEYS("cmd+9", "ctrl+alt+9"),              "Show the last tab." },
    };
    return a;
}

#undef KEYS

std::vector<std::string> default_keys(const Action& a) {
    std::vector<std::string> keys;
    std::string k = a.default_key;
    for (size_t start = 0, end; start < k.size(); start = end + 1) {
        end = k.find(' ', start);
        if (end == std::string::npos) end = k.size();
        if (end > start) keys.push_back(k.substr(start, end - start));
    }
    return keys;
}

const Action* find_action(const std::string& name) {
    for (const Action& a : actions()) {
        if (name == a.name) return &a;
    }
    return nullptr;
}

namespace {

std::string lower(std::string s) {
    for (char& ch : s) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return s;
}

// The symbols menus show, as UTF-8, and the word each stands for.
const std::pair<const char*, const char*> kSymbols[] = {
    { "⌘", "cmd" },  { "⇧", "shift" }, { "⌥", "opt" },  { "⌃", "ctrl" },
    { "←", "left" }, { "→", "right" }, { "↑", "up" },   { "↓", "down" },
    { "↩", "return" }, { "⏎", "return" }, { "⇥", "tab" }, { "⎋", "escape" },
    { "⌫", "delete" }, { "⌦", "forward_delete" }, { "↖", "home" }, { "↘", "end" },
    { "⇞", "page_up" }, { "⇟", "page_down" },
};

const char* const kNamedKeys[] = {
    "up", "down", "left", "right", "return", "tab", "space", "escape", "delete",
    "forward_delete", "home", "end", "page_up", "page_down",
};

// Other spellings of a key name.
std::string canonical_key(const std::string& k) {
    if (k == "enter") return "return";
    if (k == "esc") return "escape";
    if (k == "backspace") return "delete";
    if (k == "del") return "forward_delete";
    if (k == "pageup" || k == "pgup") return "page_up";
    if (k == "pagedown" || k == "pgdn") return "page_down";
    if (k == "plus" || k == "+") return "=";  // ⌘+ is ⌘= on the keyboard
    if (k == "minus") return "-";
    if (k == "comma") return ",";
    if (k == "period") return ".";
    return k;
}

bool is_key_name(const std::string& k) {
    if (k.size() == 1) {
        const unsigned char ch = static_cast<unsigned char>(k[0]);
        return std::isalnum(ch) || std::ispunct(ch);
    }
    for (const char* n : kNamedKeys) {
        if (k == n) return true;
    }
    if (k.size() >= 2 && k[0] == 'f') {
        const std::string digits = k.substr(1);
        if (std::all_of(digits.begin(), digits.end(), [](unsigned char d) { return std::isdigit(d); })) {
            const int n = std::stoi(digits);
            return n >= 1 && n <= 20;
        }
    }
    return false;
}

// Splits "⌥⌘←" or "opt+cmd+left" into its parts: words between '+', with any
// symbols broken out as words of their own.
std::vector<std::string> tokens(const std::string& text) {
    std::vector<std::string> out;
    std::string word;
    auto flush = [&]() {
        if (!word.empty()) out.push_back(word);
        word.clear();
    };
    for (size_t i = 0; i < text.size();) {
        bool symbol = false;
        for (const auto& [sym, name] : kSymbols) {
            const std::string s = sym;
            if (text.compare(i, s.size(), s) == 0) {
                flush();
                out.push_back(name);
                i += s.size();
                symbol = true;
                break;
            }
        }
        if (symbol) continue;
        // A '+' joins parts -- unless it's the key itself ("cmd++", "⌘+").
        if (text[i] == '+' && !(word.empty() && (i + 1 == text.size()))) {
            flush();
            ++i;
            continue;
        }
        if (text[i] == ' ' || text[i] == '-' ) {
            // "cmd-shift-d" and "cmd shift d" read the same way, but "cmd+-"
            // is the minus key.
            if (text[i] == '-' && (i + 1 == text.size() || text[i + 1] == '+')) {
                word += text[i++];
                continue;
            }
            flush();
            ++i;
            continue;
        }
        word += text[i++];
    }
    flush();
    return out;
}

} // namespace

std::optional<Chord> parse_chord(const std::string& text) {
    std::vector<std::string> parts = tokens(text);
    if (parts.empty()) return std::nullopt;
    Chord c;
    for (size_t i = 0; i < parts.size(); ++i) {
        const std::string p = lower(parts[i]);
        const bool last = i + 1 == parts.size();
        // The Super (or Windows) key is cmd's place on Linux and Windows.
        if (p == "cmd" || p == "command" || p == "super" || p == "win") c.cmd = true;
        else if (p == "shift") c.shift = true;
        else if (p == "opt" || p == "option" || p == "alt") c.opt = true;
        else if (p == "ctrl" || p == "control") c.ctrl = true;
        else if (last && is_key_name(canonical_key(p))) c.key = canonical_key(p);
        else return std::nullopt;
    }
    if (c.key.empty()) return std::nullopt;
    return c;
}

std::string to_string(const Chord& c) {
    std::string s;
    if (c.ctrl) s += "ctrl+";
    if (c.opt) s += "opt+";
    if (c.shift) s += "shift+";
    if (c.cmd) s += "cmd+";
    return s + c.key;
}

std::string label(const Chord& c) {
    std::string s;
    if (c.ctrl) s += "Ctrl+";
    if (c.opt) s += "Alt+";
    if (c.shift) s += "Shift+";
#if defined(__linux__)
    if (c.cmd) s += "Super+";
#else
    if (c.cmd) s += "Win+";
#endif
    static const std::pair<const char*, const char*> kNames[] = {
        { "return", "Enter" }, { "delete", "Backspace" }, { "forward_delete", "Del" },
        { "escape", "Esc" }, { "page_up", "PgUp" }, { "page_down", "PgDn" },
    };
    for (const auto& [key, name] : kNames) {
        if (c.key == key) return s + name;
    }
    std::string key = c.key;
    if (!key.empty()) key[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(key[0])));
    return s + key;
}

bool is_reserved(const Chord& c) {
#if defined(_WIN32)
    // The Windows key is Windows' own, and so are the Alt and Ctrl+Esc
    // shortcuts every window gets.
    if (c.cmd) return true;
    if (c.opt && !c.ctrl && (c.key == "f4" || c.key == "tab" || c.key == "escape" || c.key == "space")) return true;
    if (c.ctrl && !c.opt && c.key == "escape") return true;  // Start; with shift, Task Manager
    if (c.ctrl && c.opt && c.key == "forward_delete") return true;
    return false;
#elif defined(__linux__)
    // What the desktop takes before any window sees it, on KDE and GNOME
    // alike: Alt+Tab, Alt+F4 and Ctrl+Alt+Delete. Super shortcuts vary with
    // the desktop and its settings, so they're left to the user.
    if (c.opt && !c.ctrl && !c.cmd && (c.key == "f4" || c.key == "tab")) return true;
    if (c.ctrl && c.opt && c.key == "forward_delete") return true;
    return false;
#else
    if (c.cmd && c.ctrl && !c.opt && !c.shift && c.key == "f") return true;  // full screen
    if (!c.cmd || c.ctrl) return false;
    if (!c.opt && !c.shift && (c.key == "q" || c.key == "h" || c.key == "m" || c.key == "`" || c.key == "tab")) {
        return true;
    }
    if (c.opt && !c.shift && (c.key == "h" || c.key == "escape")) return true;  // hide others, force quit
    if (c.shift && !c.opt && c.key == "`") return true;
    return false;
#endif
}

std::vector<Binding> resolve(const std::vector<UserEntry>& user, std::vector<Problem>* problems) {
    auto report = [&](int line, const std::string& message) {
        if (problems) problems->push_back({ line, message });
    };

    struct Parsed {
        Chord chord;
        const UserEntry* entry;
    };
    std::vector<Parsed> parsed;
    for (const UserEntry& e : user) {
        std::optional<Chord> c = parse_chord(e.key);
        if (!c) {
            report(e.line, "keybindings: \"" + e.key + "\" isn't a key sink knows; skipping it");
            continue;
        }
        if (is_reserved(*c)) {
#if defined(_WIN32)
            report(e.line, "keybindings: " + to_string(*c) + " belongs to Windows and can't be changed; skipping it");
#elif defined(__linux__)
            report(e.line, "keybindings: " + to_string(*c) + " belongs to the desktop and can't be changed; skipping it");
#else
            report(e.line, "keybindings: " + to_string(*c) + " belongs to macOS and can't be changed; skipping it");
#endif
            continue;
        }
        if (!e.has_text && e.action != "none" && !find_action(e.action)) {
            report(e.line, "keybindings: \"" + e.action + "\" isn't an action (see sink --show-config --default); skipping it");
            continue;
        }
        parsed.push_back({ *c, &e });
    }

    // Defaults, minus actions the user moved and keys the user set.
    std::vector<Binding> out;
    for (const Action& a : actions()) {
        const bool moved = std::any_of(parsed.begin(), parsed.end(), [&](const Parsed& p) {
            return !p.entry->has_text && p.entry->action == a.name;
        });
        if (moved) continue;
        for (const std::string& key : default_keys(a)) {
            const Chord c = *parse_chord(key);
            const bool taken = std::any_of(parsed.begin(), parsed.end(), [&](const Parsed& p) { return p.chord == c; });
            if (!taken) out.push_back({ c, a.name, "" });
        }
    }
    // The user's, the last of any repeated key winning.
    for (const Parsed& p : parsed) {
        out.erase(std::remove_if(out.begin(), out.end(), [&](const Binding& b) { return b.chord == p.chord; }), out.end());
        if (p.entry->has_text) out.push_back({ p.chord, "", p.entry->text });
        else if (p.entry->action != "none") out.push_back({ p.chord, p.entry->action, "" });
    }
    return out;
}

const Binding* find(const std::vector<Binding>& bindings, const Chord& c) {
    for (const Binding& b : bindings) {
        if (b.chord == c) return &b;
    }
    return nullptr;
}

std::optional<Chord> key_for(const std::vector<Binding>& bindings, const std::string& action) {
    for (const Binding& b : bindings) {
        if (b.action == action) return b.chord;
    }
    return std::nullopt;
}

} // namespace keybindings
