// print_win.cpp end to end: prints through Microsoft Print to PDF (every
// Windows 10 and 11 has it) into a file, with no dialog, and checks the
// file. Skipped when that printer isn't installed. The PDF stays in the temp
// folder, to look at.
#include "print_win.hpp"

#include <cstdio>
#include <string>

int main() {
    HDC dc = CreateDCW(L"WINSPOOL", L"Microsoft Print to PDF", nullptr, nullptr);
    if (!dc) {
        std::printf("SKIP: no Microsoft Print to PDF printer\n");
        return 0;
    }
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    const std::wstring out = std::wstring(temp) + L"sink-print-test.pdf";
    DeleteFileW(out.c_str());

    // Two pages' worth: a page holds about 60 lines at 10pt with inch margins.
    std::string text = "sink print test\n\twith a tab, and a line long enough to wrap: ";
    text += std::string(150, 'x') + "\n";
    for (int i = 1; i <= 80; ++i) text += "line " + std::to_string(i) + "\n";
    const int pages = print_win::print_text(dc, text, out.c_str());
    DeleteDC(dc);

    // The PDF printer writes the file as the spooler gets to it.
    WIN32_FILE_ATTRIBUTE_DATA info{};
    bool written = false;
    for (int i = 0; i < 100 && !written; ++i) {
        Sleep(100);
        written = GetFileAttributesExW(out.c_str(), GetFileExInfoStandard, &info) && info.nFileSizeLow > 2000;
    }
    std::printf("pages=%d size=%lu file=%ls\n", pages, info.nFileSizeLow, out.c_str());
    const bool ok = pages == 2 && written;
    std::printf(ok ? "ok\n" : "FAIL\n");
    return ok ? 0 : 1;
}
