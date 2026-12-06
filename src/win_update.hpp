#pragma once

// Updates on Windows, through WinSparkle -- Sparkle's counterpart, reading
// the same appcast as the Mac and trusting the same EdDSA key.

namespace win_update {

// Starts the daily background check. Does nothing unless WinSparkle.dll is
// beside sink.exe, which only a packaged sink has.
void start();

// Whether start() found WinSparkle, so "Check for Updates…" belongs in the
// menu.
bool available();

// Checks now, showing WinSparkle's window whatever it finds.
void check_now();

// Stops WinSparkle before sink exits.
void stop();

} // namespace win_update
