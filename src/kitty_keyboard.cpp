#include "kitty_keyboard.hpp"

namespace kitty_keyboard {

namespace {

// The protocol's modifier bitfield, before the +1 it carries on the wire.
int modifier_bits(SDL_Keymod mod) {
    int m = 0;
    if (mod & SDL_KMOD_SHIFT) m |= 1;
    if (mod & SDL_KMOD_ALT)   m |= 2;
    if (mod & SDL_KMOD_CTRL)  m |= 4;
    if (mod & SDL_KMOD_GUI)   m |= 8;
    return m;
}

// Keys with an established CSI form: the modifiers ride in that form rather
// than in a CSI u sequence, which is what keeps them working for readers that
// only understand the legacy encoding.
struct FunctionalKey {
    SDL_Keycode sym;
    char final_byte; // 0 when the key uses the CSI <number> ~ form instead
    int number;
};
constexpr FunctionalKey kFunctionalKeys[] = {
    { SDLK_UP,       'A', 1 },  { SDLK_DOWN,     'B', 1 },
    { SDLK_RIGHT,    'C', 1 },  { SDLK_LEFT,     'D', 1 },
    { SDLK_HOME,     'H', 1 },  { SDLK_END,      'F', 1 },
    { SDLK_F1,       'P', 1 },  { SDLK_F2,       'Q', 1 },
    { SDLK_F3,       'R', 1 },  { SDLK_F4,       'S', 1 },
    { SDLK_INSERT,    0,  2 },  { SDLK_DELETE,    0,  3 },
    { SDLK_PAGEUP,    0,  5 },  { SDLK_PAGEDOWN,  0,  6 },
    { SDLK_F5,        0, 15 },  { SDLK_F6,        0, 17 },
    { SDLK_F7,        0, 18 },  { SDLK_F8,        0, 19 },
    { SDLK_F9,        0, 20 },  { SDLK_F10,       0, 21 },
    { SDLK_F11,       0, 23 },  { SDLK_F12,       0, 24 },
};

bool is_codepoint(SDL_Keycode k) {
    return k > 0 && k < 0x110000 && !(k & SDLK_SCANCODE_MASK);
}

} // namespace

char32_t base_layout_key(SDL_Scancode sc) {
    if (sc >= SDL_SCANCODE_A && sc <= SDL_SCANCODE_Z) return U'a' + (sc - SDL_SCANCODE_A);
    if (sc >= SDL_SCANCODE_1 && sc <= SDL_SCANCODE_9) return U'1' + (sc - SDL_SCANCODE_1);
    switch (sc) {
        case SDL_SCANCODE_0:            return U'0';
        case SDL_SCANCODE_MINUS:        return U'-';
        case SDL_SCANCODE_EQUALS:       return U'=';
        case SDL_SCANCODE_LEFTBRACKET:  return U'[';
        case SDL_SCANCODE_RIGHTBRACKET: return U']';
        case SDL_SCANCODE_BACKSLASH:    return U'\\';
        case SDL_SCANCODE_NONUSHASH:    return U'\\'; // where ISO boards put it
        case SDL_SCANCODE_SEMICOLON:    return U';';
        case SDL_SCANCODE_APOSTROPHE:   return U'\'';
        case SDL_SCANCODE_GRAVE:        return U'`';
        case SDL_SCANCODE_COMMA:        return U',';
        case SDL_SCANCODE_PERIOD:       return U'.';
        case SDL_SCANCODE_SLASH:        return U'/';
        case SDL_SCANCODE_SPACE:        return U' ';
        default:                        return 0;
    }
}

// `event_type` is 1 press, 2 repeat, 3 release, and is only ever emitted when
// the app asked for event reporting.
bool encode(const Key& key, int flags, std::string& out) {
    if (!(flags & kDisambiguate)) return false;
    const bool report_events = (flags & kReportEvents) != 0;
    if (!key.is_press && !report_events) return false; // releases are invisible otherwise

    const SDL_Keycode sym = key.sym;
    const int mods = modifier_bits(key.mod);
    const int event_type = key.is_press ? (key.is_repeat ? 2 : 1) : 3;

    // The modifier field is omitted when there is nothing to report, unless an
    // event type has to be carried -- the two share one parameter.
    auto suffix = [&](int leading) {
        std::string t;
        if (mods != 0 || report_events) {
            t += std::to_string(leading);
            t += ';';
            t += std::to_string(mods + 1);
            if (report_events) {
                t += ':';
                t += std::to_string(event_type);
            }
        } else if (leading != 1) {
            t += std::to_string(leading);
        }
        return t;
    };

    for (const FunctionalKey& k : kFunctionalKeys) {
        if (k.sym != sym) continue;
        // Unmodified arrows with nothing to report are left alone so DECCKM
        // still decides between the CSI and SS3 forms for them.
        if (mods == 0 && !report_events) return false;
        out = "\x1b[";
        out += suffix(k.number);
        out += k.final_byte ? k.final_byte : '~';
        return true;
    }

    // Keys the protocol gives a codepoint of their own.
    char32_t code = 0;
    switch (sym) {
        case SDLK_ESCAPE:    code = 27;  break;
        case SDLK_RETURN:
        case SDLK_KP_ENTER:  code = 13;  break;
        case SDLK_TAB:       code = 9;   break;
        case SDLK_BACKSPACE: code = 127; break;
        default:
            // Printable keys carry their unshifted Unicode codepoint, which is
            // what an SDL keycode already is once the scancode-namespace bit
            // is ruled out.
            if (is_codepoint(sym)) code = static_cast<char32_t>(sym);
            break;
    }
    if (code == 0) return false;

    // A printable key held with nothing but Shift (or a text-typing Option)
    // types text, and the protocol sends that as the text itself -- its
    // press, repeat and release all -- unless an app asks for every key as
    // an escape code, which sink doesn't offer. Encoding it too sent the
    // letter twice: Shift+A reached the app as ESC[97;2u and then as "A".
    const bool printable = sym != SDLK_ESCAPE && sym != SDLK_RETURN && sym != SDLK_KP_ENTER &&
                           sym != SDLK_TAB && sym != SDLK_BACKSPACE;
    const int text_mods = 1 | (key.option_types_text ? 2 : 0);
    if (printable && (mods & ~text_mods) == 0) return false;

    // Escape is re-encoded even unmodified -- telling it apart from the ESC
    // that introduces every other sequence is the whole point of the flag.
    // Everything else keeps its legacy byte until a modifier makes it
    // ambiguous, so plain typing, Enter, Tab and Backspace are untouched.
    if (mods == 0 && !report_events && sym != SDLK_ESCAPE) return false;

    out = "\x1b[";
    out += std::to_string(static_cast<unsigned>(code));

    // Alternate keys: code:shifted:base. The shifted key only while Shift is
    // held, the base key only when the layout puts something else on that
    // physical key (an AZERTY a, a QWERTZ z); an empty middle field keeps the
    // base key's place when there's no shifted key to give.
    if ((flags & kAlternateKeys) && printable) {
        char32_t shifted = 0;
        if ((mods & 1) && is_codepoint(key.shifted) &&
            static_cast<char32_t>(key.shifted) != code) {
            shifted = static_cast<char32_t>(key.shifted);
        }
        char32_t base = base_layout_key(key.scancode);
        if (base == code) base = 0;
        if (shifted || base) {
            out += ':';
            if (shifted) out += std::to_string(static_cast<unsigned>(shifted));
            if (base) {
                out += ':';
                out += std::to_string(static_cast<unsigned>(base));
            }
        }
    }

    if (mods != 0 || report_events) {
        out += ';';
        out += std::to_string(mods + 1);
        if (report_events) {
            out += ':';
            out += std::to_string(event_type);
        }
    }
    out += 'u';
    return true;
}

} // namespace kitty_keyboard
