// The kitty keyboard protocol: turning a key event into the escape code an
// app that negotiated the protocol expects.
//
// Only the keys the protocol actually disambiguates are re-encoded. Ordinary
// typing keeps arriving as SDL_EVENT_TEXT_INPUT and is written through
// untouched, which is what keeps dead keys, IME and international layouts
// working -- reporting every key as an escape code (the protocol's flag 8)
// would mean taking that path over, and is deliberately not supported.
#pragma once

#include <SDL3/SDL_keycode.h>
#include <SDL3/SDL_scancode.h>

#include <string>

namespace kitty_keyboard {

// The protocol's progressive enhancement flags.
constexpr int kDisambiguate = 1;   // Ctrl/Alt/Esc get CSI u forms
constexpr int kReportEvents = 2;   // press/repeat/release
constexpr int kAlternateKeys = 4;  // the shifted key and the US-layout key too
// What sink honors. Incoming flags are masked to this, so the query reply
// describes what will really happen rather than what was asked for -- which
// is how the protocol expects negotiation to work.
constexpr int kSupported = kDisambiguate | kReportEvents | kAlternateKeys;

struct Key {
    SDL_Keycode sym = 0;           // the key's unshifted keycode, as SDL reports it
    SDL_Keycode shifted = 0;       // what it types with Shift on this layout; 0 if unknown
    SDL_Scancode scancode = SDL_SCANCODE_UNKNOWN; // the physical key
    SDL_Keymod mod = SDL_KMOD_NONE;
    bool is_press = true;          // false for a release
    bool is_repeat = false;
    // True when Option isn't acting as Meta, so that Option plus a key types a
    // character (é, ø, a dead key) rather than being a modifier for the app.
    bool option_types_text = true;
};

// Builds the sequence for one key event, or returns false to mean "this key
// is not one the protocol changes here -- use the existing handling".
bool encode(const Key& key, int flags, std::string& out);

// The character the physical key types on a US (PC-101) layout, unshifted:
// the protocol's "base layout key". 0 for keys with no character.
char32_t base_layout_key(SDL_Scancode scancode);

} // namespace kitty_keyboard
