#pragma once

// sink.toml, version 1: the key registry, the in-memory model, and reading a
// document into it.
//
// Every key sink understands is described once, in the registry (see
// config::keys()): its path, type, default, allowed range and documentation.
// Validation, `sink --show-config`, the JSON schema and the README reference
// are all generated from it, so they cannot disagree with each other or with
// what sink actually reads.
//
// Values are kept generically, by key path, rather than in a struct per
// section: a preset stores only the keys it overrides, and anything sink does
// not recognise is left exactly as the user wrote it. resolve_preset() turns a
// preset into the fully-populated PresetValues the rest of sink uses.

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace config {

constexpr int kCurrentVersion = 1;

// ---- Values ----------------------------------------------------------------

using StringList = std::vector<std::string>;
using StringMap = std::vector<std::pair<std::string, std::string>>;  // in file order
using Value = std::variant<bool, int64_t, double, std::string, StringList, StringMap>;

enum class KeyType {
    Bool,
    Int,
    Float,
    String,
    Path,        // a file path, or a name with no '/' (see is_path())
    BoolOrChoice,// true, false, or one of KeyInfo::choices
    Choice,      // one of KeyInfo::choices, matched regardless of case
    Color,       // "#rrggbb" or "#rgb"; "" for the theme's
    ColorList,   // up to 16 colors
    Strings,     // a list of strings
    Table,       // a table of string values: [shell.env]
    Keybindings  // [keybindings]: key = "action" | "none" | { text = "..." }
};

// In a [keybindings] value as read, text to send is marked with this first
// byte, so one string can carry either an action's name or text.
constexpr char kKeybindingText = '\x01';

// Which part of the file a key lives in. Global keys are written at their
// path from the top of the document ("terminal.scrollback_lines"); preset keys
// at their path inside [presets.<name>] ("exposure").
enum class Scope { Global, Preset };

struct KeyInfo {
    const char* path;
    Scope scope;
    KeyType type;
    Value default_value;
    double min = 0;      // Int and Float only
    double max = 0;
    StringList choices;  // BoolOrChoice, Choice; for Path, the names it accepts besides paths
    const char* doc;
};

// Every key, in the order the reference documents them.
const std::vector<KeyInfo>& keys();
const KeyInfo* find_key(Scope scope, const std::string& path);

// ---- Model -----------------------------------------------------------------

// A value as found in the file, with where it was, so a problem can be
// reported against the line the user needs to look at.
struct Setting {
    Value value;
    int line = 0;
};

using SettingMap = std::map<std::string, Setting>;  // key path -> setting

struct Diagnostic {
    int line = 0;          // 1-based; 0 when there is no meaningful line
    std::string message;
    std::string file;      // an included file it's about; empty for sink.toml itself
};

struct Config {
    int version = kCurrentVersion;
    SettingMap global;                          // validated global keys
    std::map<std::string, SettingMap> presets;  // user presets: name -> overrides
    std::vector<std::string> preset_order;      // names as they appear in the file
    // [edits]: changes made in Settings on top of the active preset, kept
    // until they're saved into a preset ("save", "new") or dropped by picking
    // a preset. Same keys as a preset.
    SettingMap edits;
    std::vector<Diagnostic> warnings;           // unknown keys, out-of-range values
    // Presets sink.toml itself has a table for. The rest come only from
    // included files, which sink never writes, so they can't be renamed or
    // deleted from Settings (changes to them still go into sink.toml).
    std::vector<std::string> own_presets;
    std::vector<std::string> included_files;    // every file read for this config, in order
};

// The values a preset resolves to: its overrides on top of the built-in it
// shares a name with (if any) on top of the registry defaults.
struct PresetValues {
    std::string name;
    std::string background;    // a path, or a built-in background's name
    std::string background_fit;  // "stretch", "fill" or "fit"
    std::string font;          // a path, or a font name
    double font_size = 15;
    double line_height = 1;
    double exposure = 0;
    double hue_shift = 0;
    bool crt = false;
    bool hdr_text = false;
    bool ligatures = true;
    bool improve_contrast = false;
    double minimum_contrast = 1;
    bool title_bar = true;
    bool typing_animation = true;
    std::string theme;         // a bundled theme's name, as the theme spells it
    // Overrides of the theme's colors: "#rrggbb", or "" to keep the theme's.
    std::string foreground, background_color, cursor, selection;
    StringList palette;        // replaces the theme's first palette.size() colors
    StringList gradient_colors;
    double gradient_angle = 45;
    StringList gel_colors;
    double gel_speed = 1;
    double glass_tint = 0.3;
    double glass_roughness = 0.5;
    std::string shader_file;   // a path, for background = "shader"
    std::string image_file;    // a path, for background = "image"
    std::string video_file;    // a path, for background = "video"
};

struct BuiltinPreset {
    const char* name;
    std::vector<std::pair<std::string, Value>> overrides;  // preset-scope paths
};

const std::vector<BuiltinPreset>& builtin_presets();
bool is_builtin(const std::string& preset_name);

// ---- Reading ---------------------------------------------------------------

// Parses TOML text and validates it into a Config.
//
// On a syntax error returns nullopt and fills `error` with the line and
// message; the caller must then leave the file alone rather than overwrite
// what the user is in the middle of editing.
//
// Otherwise never fails: a value of the wrong type is reported in warnings
// and left out (so the default applies), one out of range is clamped and
// reported, and unknown keys are reported but otherwise ignored -- they stay
// in the file untouched.
std::optional<Config> read_text(const std::string& text, Diagnostic& error);

// Reads `text` (sink.toml, at `path`) along with the files its `include`
// names, and the files those include, up to 8 deep. Each included file is a
// base the next one, and finally sink.toml, override key by key -- so a
// setting in sink.toml always wins, and Settings (which writes only sink.toml)
// always takes effect. Relative include paths are relative to the file that
// names them. A missing, unreadable or broken include is a warning, naming
// the file, and is skipped; only a syntax error in sink.toml itself fails.
// `load` returns a file's contents, or nullopt if it can't be read.
std::optional<Config> read_with_includes(const std::string& text, const std::string& path, Diagnostic& error,
                                         const std::function<std::optional<std::string>(const std::string&)>& load);

bool is_own_preset(const Config& c, const std::string& name);

// Typed access to a global key, falling back to its registry default.
bool global_bool(const Config& c, const std::string& path);
int64_t global_int(const Config& c, const std::string& path);
std::string global_string(const Config& c, const std::string& path);
StringList global_strings(const Config& c, const std::string& path);
StringMap global_table(const Config& c, const std::string& path);

// keyboard.option_as_meta as one of "none", "left", "right", "both".
std::string option_as_meta(const Config& c);

// The active preset's name (top-level `preset`), or "pool" when it names
// nothing that exists.
std::string active_preset(const Config& c);

// Every preset name: built-ins first in their defined order, then the user's
// in file order. A user preset may not take a built-in's name.
std::vector<std::string> preset_names(const Config& c);
bool preset_exists(const Config& c, const std::string& name);

PresetValues resolve_preset(const Config& c, const std::string& name);

// What windows on the active preset show: it, with [edits] on top.
PresetValues resolve_active(const Config& c);

// One setting of a preset (preset-scope path), without [edits].
Value preset_value(const Config& c, const std::string& name, const std::string& path);

// ---- Generating and migrating -------------------------------------------------

// A complete sink.toml for `c`, with the header comment: `preset`, then the
// global keys that differ from their defaults grouped by table, then each
// user preset's overrides. Used for new files and migrations; edits to an
// existing file go through the in-place editor instead, which keeps the
// user's comments and layout.
std::string generate(const Config& c);

// Whether `text` is a version 0 file: the format before this one, which had no
// `version` key, kept `active_preset` at the top and wrote every setting into
// every preset under the old names (video_path, vibrancy_enabled, ...). A file
// with no `version` and none of those is read as current, so a config written
// by hand from the documentation needn't start with `version = 1`.
bool is_v0(const std::string& text);

// Converts a version 0 file to current text. Keys are renamed, values equal
// to their defaults dropped, scrollback_lines moved out of presets (the active
// preset's value is kept), and a customised "pool" -- now a built-in that
// can't be redefined -- becomes "pool copy", staying active if it was.
// nullopt if `text` does not parse.
std::optional<std::string> migrate_v0(const std::string& text);

// Converts the pre-TOML configuration: ~/.config/sink/config.txt and the
// presets/*.txt files beside it, given as file name -> contents, into
// current text.
std::string migrate_legacy(const std::string& config_txt,
                           const std::map<std::string, std::string>& preset_files);

// ---- Reference -----------------------------------------------------------------
//
// All generated from keys(), so none of them can disagree with what sink
// actually reads.

// Where the JSON schema is published. Files sink creates name it on their
// first line (`#:schema ...`), which editors with Taplo-based TOML support
// (VS Code, Zed, Neovim) use for completion and checking.
constexpr const char* kSchemaUrl =
    "https://raw.githubusercontent.com/skyscapeparadise/sink/main/sink.schema.json";

// Every setting at its default, each with its documentation, as a valid
// sink.toml (`sink --show-config --default`).
std::string reference_toml();

// Every setting as sink reads `c`, defaults filled in, every preset in full
// (`sink --show-config`).
std::string effective_toml(const Config& c);

// A JSON Schema (draft-07) for sink.toml. The copy at kSchemaUrl is checked
// against this by the tests.
std::string json_schema();

// ---- Paths -----------------------------------------------------------------

// A value is a path if it contains '/' or starts with '~'; otherwise it names
// something sink ships (a background, a font).
bool is_path(const std::string& value);
std::string expand_home(const std::string& path);    // "~/x" -> "/Users/me/x"
std::string contract_home(const std::string& path);  // "/Users/me/x" -> "~/x"

// ---- Writing values ----------------------------------------------------------

// A value as TOML source text: strings quoted and escaped, floats with no
// binary noise (0.834762, not 0.83476197719573975).
std::string to_toml(const Value& v);

// A key as TOML source text: bare when it can be, quoted otherwise.
std::string toml_key(const std::string& key);

} // namespace config
