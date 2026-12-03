#include "print_win.hpp"

#include "win_util.hpp"

#include <algorithm>
#include <vector>

namespace print_win {

int print_text(HDC dc, const std::string& text_utf8, const wchar_t* output_file) {
    if (!dc) return -1;

    // The text as lines: tabs to the next multiple of 8, CRs dropped.
    std::vector<std::wstring> lines(1);
    for (wchar_t ch : win::widen(text_utf8)) {
        if (ch == L'\n') lines.emplace_back();
        else if (ch == L'\t') lines.back().append(8 - lines.back().size() % 8, L' ');
        else if (ch != L'\r') lines.back() += ch;
    }
    while (lines.size() > 1 && lines.back().empty()) lines.pop_back();

    const int dpi_x = GetDeviceCaps(dc, LOGPIXELSX), dpi_y = GetDeviceCaps(dc, LOGPIXELSY);
    const int page_w = GetDeviceCaps(dc, PHYSICALWIDTH), page_h = GetDeviceCaps(dc, PHYSICALHEIGHT);
    const int off_x = GetDeviceCaps(dc, PHYSICALOFFSETX), off_y = GetDeviceCaps(dc, PHYSICALOFFSETY);
    // One inch in from the paper's edges, in the printable area's coordinates.
    const int left = dpi_x - off_x, top = dpi_y - off_y;
    const int right = page_w - dpi_x - off_x, bottom = page_h - dpi_y - off_y;

    HFONT font = CreateFontW(-MulDiv(10, dpi_y, 72), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                             OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, DEFAULT_QUALITY, FIXED_PITCH | FF_MODERN,
                             L"Consolas");
    HGDIOBJ old_font = SelectObject(dc, font);
    TEXTMETRICW tm{};
    GetTextMetricsW(dc, &tm);
    const int line_h = tm.tmHeight + tm.tmExternalLeading;
    const int columns = std::max<int>(1, (right - left) / std::max<int>(1, tm.tmAveCharWidth));
    const int rows = std::max(1, (bottom - top) / std::max(1, line_h));

    // Wrapped as the page needs: a monospaced face, so by columns.
    std::vector<std::wstring> printed;
    for (const std::wstring& line : lines) {
        if (line.empty()) { printed.emplace_back(); continue; }
        for (size_t at = 0; at < line.size(); at += static_cast<size_t>(columns)) {
            printed.push_back(line.substr(at, static_cast<size_t>(columns)));
        }
    }

    int pages = -1;
    DOCINFOW doc{};
    doc.cbSize = sizeof(doc);
    doc.lpszDocName = L"sink";
    doc.lpszOutput = output_file;
    if (StartDocW(dc, &doc) > 0) {
        pages = 0;
        for (size_t i = 0; i < printed.size(); i += static_cast<size_t>(rows)) {
            if (StartPage(dc) <= 0) break;
            SelectObject(dc, font);  // pages may reset the DC's objects
            SetTextColor(dc, RGB(0, 0, 0));
            SetBkMode(dc, TRANSPARENT);
            for (size_t r = 0; r < static_cast<size_t>(rows) && i + r < printed.size(); ++r) {
                const std::wstring& s = printed[i + r];
                TextOutW(dc, left, top + static_cast<int>(r) * line_h, s.c_str(), static_cast<int>(s.size()));
            }
            EndPage(dc);
            ++pages;
        }
        EndDoc(dc);
    }
    SelectObject(dc, old_font);
    DeleteObject(font);
    return pages;
}

} // namespace print_win
