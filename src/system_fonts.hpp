#pragma once

// Finding an installed font by name, through the platform's font database:
// CoreText on macOS, DirectWrite on Windows. Elsewhere there is nothing yet,
// and a font name that isn't sink's own simply isn't found (sink falls back
// to its bundled font).

#include <optional>
#include <string>

namespace system_fonts {

struct Found {
    std::string path;    // the font file
    std::string family;  // which face to use, when the file holds several (.ttc)
    std::string style;
    int face = -1;       // that face's index in the file, when the database says
};

// `name` is a family ("JetBrains Mono", the regular upright face is chosen) or
// a full or PostScript name ("JetBrains Mono Bold", "JetBrainsMono-Bold").
// Family names match regardless of case.
std::optional<Found> find(const std::string& name);

// An installed font that has `codepoint`, as the system's own text
// rendering would pick one, for what no font sink has open covers. Windows
// only (DirectWrite's font fallback); macOS keeps its fixed list
// (font_manager.cpp).
std::optional<Found> fallback_for(char32_t codepoint);

} // namespace system_fonts
