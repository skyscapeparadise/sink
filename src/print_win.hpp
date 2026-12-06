#pragma once

// Printing the terminal's text on Windows, as macOS prints it: a monospaced
// 10pt face (Consolas), long lines wrapped, as many pages as it takes,
// one-inch margins. platform_win.cpp asks for the printer with the print
// dialog; this does the rest, apart from any dialog so it can be tested.

#if defined(_WIN32)

#include <windows.h>

#include <string>

namespace print_win {

// Prints `text_utf8` on the printer `dc`. `output_file`, when given, is
// where a printer that writes files (Microsoft Print to PDF) puts it,
// without asking. Returns the number of pages printed, or -1.
int print_text(HDC dc, const std::string& text_utf8, const wchar_t* output_file = nullptr);

} // namespace print_win

#endif
