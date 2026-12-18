#pragma once

// Printing the terminal's text on Linux, as macOS and Windows print it: a
// monospaced 10pt face, long lines wrapped, as many pages as it takes,
// one-inch margins. The desktop's own print dialog is asked for through
// xdg-desktop-portal (org.freedesktop.portal.Print), which KDE, GNOME and
// sandboxed apps share; the text is set into a PDF of the paper chosen there
// by Pango and Cairo, and handed back to the portal to print. Without a
// portal, the PDF opens in the default viewer instead. libdbus, Pango and
// Cairo are opened at run time, so sink starts without them.

#if defined(__linux__)

#include <string>

namespace print_linux {

// Shows the print dialog and prints `text_utf8`, on a thread of its own:
// returns at once.
void print(const std::string& text_utf8);

// Writes `text_utf8` as a PDF to `path`, on paper `width_pt` x `height_pt`
// (points, 1/72 inch). Returns the number of pages, or -1. What print()
// prints, apart from any dialog so it can be tested.
int write_pdf(const std::string& text_utf8, const std::string& path, double width_pt, double height_pt);

} // namespace print_linux

#endif
