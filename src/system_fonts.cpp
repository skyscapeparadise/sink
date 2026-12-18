#include "system_fonts.hpp"

#if defined(__APPLE__)

#include <CoreFoundation/CoreFoundation.h>
#include <CoreText/CoreText.h>

#include <cmath>
#include <strings.h>
#include <vector>

namespace system_fonts {
namespace {

// Releases a CoreFoundation object when it goes out of scope.
template <typename T>
struct CF {
    T ref = nullptr;
    explicit CF(T r = nullptr) : ref(r) {}
    ~CF() { if (ref) CFRelease(ref); }
    CF(const CF&) = delete;
    CF& operator=(const CF&) = delete;
    explicit operator bool() const { return ref != nullptr; }
};

std::string to_string(CFStringRef s) {
    if (!s) return std::string();
    CFIndex len = CFStringGetMaximumSizeForEncoding(CFStringGetLength(s), kCFStringEncodingUTF8) + 1;
    std::vector<char> buf(static_cast<size_t>(len));
    if (!CFStringGetCString(s, buf.data(), len, kCFStringEncodingUTF8)) return std::string();
    return buf.data();
}

std::string attribute_string(CTFontDescriptorRef d, CFStringRef attribute) {
    CF<CFStringRef> v(static_cast<CFStringRef>(CTFontDescriptorCopyAttribute(d, attribute)));
    return v ? to_string(v.ref) : std::string();
}

std::optional<Found> found_from(CTFontDescriptorRef d) {
    CF<CFURLRef> url(static_cast<CFURLRef>(CTFontDescriptorCopyAttribute(d, kCTFontURLAttribute)));
    if (!url) return std::nullopt;
    char path[4096];
    if (!CFURLGetFileSystemRepresentation(url.ref, true, reinterpret_cast<UInt8*>(path), sizeof(path))) {
        return std::nullopt;
    }
    return Found{ path, attribute_string(d, kCTFontFamilyNameAttribute), attribute_string(d, kCTFontStyleNameAttribute) };
}

// How far a face is from regular upright: italic counts heavily, then
// distance from normal weight.
double distance_from_regular(CTFontDescriptorRef d) {
    CF<CFDictionaryRef> traits(static_cast<CFDictionaryRef>(CTFontDescriptorCopyAttribute(d, kCTFontTraitsAttribute)));
    double score = 0;
    if (traits) {
        if (auto sym = static_cast<CFNumberRef>(CFDictionaryGetValue(traits.ref, kCTFontSymbolicTrait))) {
            uint32_t bits = 0;
            CFNumberGetValue(sym, kCFNumberSInt32Type, &bits);
            if (bits & kCTFontItalicTrait) score += 10;
        }
        if (auto weight = static_cast<CFNumberRef>(CFDictionaryGetValue(traits.ref, kCTFontWeightTrait))) {
            double w = 0;
            CFNumberGetValue(weight, kCFNumberDoubleType, &w);
            score += std::fabs(w);
        }
    }
    return score;
}

// The installed family whose name matches `name` regardless of case.
std::optional<std::string> family_named(const std::string& name) {
    CF<CFArrayRef> families(CTFontManagerCopyAvailableFontFamilyNames());
    if (!families) return std::nullopt;
    for (CFIndex i = 0; i < CFArrayGetCount(families.ref); ++i) {
        std::string family = to_string(static_cast<CFStringRef>(CFArrayGetValueAtIndex(families.ref, i)));
        if (strcasecmp(family.c_str(), name.c_str()) == 0) return family;
    }
    return std::nullopt;
}

} // namespace

std::optional<Found> find(const std::string& name) {
    if (name.empty()) return std::nullopt;
    CF<CFStringRef> cf_name(CFStringCreateWithCString(nullptr, name.c_str(), kCFStringEncodingUTF8));
    if (!cf_name) return std::nullopt;

    // A family: its most regular face.
    if (std::optional<std::string> family = family_named(name)) {
        CF<CFStringRef> cf_family(CFStringCreateWithCString(nullptr, family->c_str(), kCFStringEncodingUTF8));
        const void* keys[] = { kCTFontFamilyNameAttribute };
        const void* values[] = { cf_family.ref };
        CF<CFDictionaryRef> attrs(CFDictionaryCreate(nullptr, keys, values, 1, &kCFTypeDictionaryKeyCallBacks,
                                                     &kCFTypeDictionaryValueCallBacks));
        CF<CTFontDescriptorRef> wanted(CTFontDescriptorCreateWithAttributes(attrs.ref));
        CF<CFSetRef> mandatory(CFSetCreate(nullptr, keys, 1, &kCFTypeSetCallBacks));
        CF<CFArrayRef> faces(CTFontDescriptorCreateMatchingFontDescriptors(wanted.ref, mandatory.ref));
        if (faces && CFArrayGetCount(faces.ref) > 0) {
            CTFontDescriptorRef best = nullptr;
            double best_score = 0;
            for (CFIndex i = 0; i < CFArrayGetCount(faces.ref); ++i) {
                auto d = static_cast<CTFontDescriptorRef>(CFArrayGetValueAtIndex(faces.ref, i));
                double score = distance_from_regular(d);
                if (!best || score < best_score) { best = d; best_score = score; }
            }
            if (best) return found_from(best);
        }
    }

    // A full or PostScript name. CoreText substitutes a default font for a
    // name it doesn't know, so the match has to be checked.
    CF<CTFontDescriptorRef> named(CTFontDescriptorCreateWithNameAndSize(cf_name.ref, 0));
    CF<CTFontDescriptorRef> match(CTFontDescriptorCreateMatchingFontDescriptor(named.ref, nullptr));
    if (!match) return std::nullopt;
    const std::string postscript = attribute_string(match.ref, kCTFontNameAttribute);
    const std::string display = attribute_string(match.ref, kCTFontDisplayNameAttribute);
    if (strcasecmp(postscript.c_str(), name.c_str()) != 0 && strcasecmp(display.c_str(), name.c_str()) != 0) {
        return std::nullopt;
    }
    return found_from(match.ref);
}

// macOS falls back through a fixed list of its own faces (font_manager.cpp).
std::optional<Found> fallback_for(char32_t) { return std::nullopt; }

} // namespace system_fonts

#elif defined(_WIN32)

#include "win_util.hpp"

#include <dwrite_2.h>

#include <vector>

namespace system_fonts {
namespace {

// Releases a COM object when it goes out of scope.
template <typename T>
struct Com {
    T* p = nullptr;
    Com() = default;
    Com(const Com&) = delete;
    Com& operator=(const Com&) = delete;
    ~Com() { if (p) p->Release(); }
    T** put() { return &p; }
    T* operator->() const { return p; }
    explicit operator bool() const { return p != nullptr; }
};

IDWriteFactory2* factory() {
    // Shared, for the life of the process: DirectWrite caches the system's
    // font list in it, which is what makes the lookups below quick.
    static IDWriteFactory2* f = [] {
        IDWriteFactory2* made = nullptr;
        DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory2),
                            reinterpret_cast<IUnknown**>(&made));
        return made;
    }();
    return f;
}

// The English name if there is one, or the first.
std::string name_from(IDWriteLocalizedStrings* names) {
    if (!names || names->GetCount() == 0) return {};
    UINT32 index = 0;
    BOOL exists = FALSE;
    names->FindLocaleName(L"en-us", &index, &exists);
    if (!exists) index = 0;
    UINT32 len = 0;
    if (FAILED(names->GetStringLength(index, &len))) return {};
    std::wstring s(len + 1, L'\0');
    if (FAILED(names->GetString(index, s.data(), len + 1))) return {};
    s.resize(len);
    return win::narrow(s);
}

// The file a font is in, and which face of it. Fonts that aren't files on
// this machine (cloud fonts not yet downloaded) aren't anything sink can
// open, so they're skipped.
std::optional<Found> found_from(IDWriteFont* font) {
    Com<IDWriteFontFace> face;
    if (!font || FAILED(font->CreateFontFace(face.put()))) return std::nullopt;
    UINT32 count = 0;
    if (FAILED(face->GetFiles(&count, nullptr)) || count < 1) return std::nullopt;
    std::vector<IDWriteFontFile*> files(count, nullptr);
    if (FAILED(face->GetFiles(&count, files.data()))) return std::nullopt;
    std::optional<Found> found;
    Com<IDWriteFontFileLoader> loader;
    Com<IDWriteLocalFontFileLoader> local;
    const void* key = nullptr;
    UINT32 key_size = 0, len = 0;
    if (SUCCEEDED(files[0]->GetLoader(loader.put())) &&
        SUCCEEDED(loader->QueryInterface(__uuidof(IDWriteLocalFontFileLoader), reinterpret_cast<void**>(local.put()))) &&
        SUCCEEDED(files[0]->GetReferenceKey(&key, &key_size)) &&
        SUCCEEDED(local->GetFilePathLengthFromKey(key, key_size, &len))) {
        std::wstring path(len + 1, L'\0');
        if (SUCCEEDED(local->GetFilePathFromKey(key, key_size, path.data(), len + 1))) {
            path.resize(len);
            Found f;
            f.path = win::narrow(path);
            Com<IDWriteFontFamily> family;
            Com<IDWriteLocalizedStrings> family_names, face_names;
            if (SUCCEEDED(font->GetFontFamily(family.put())) && SUCCEEDED(family->GetFamilyNames(family_names.put()))) {
                f.family = name_from(family_names.p);
            }
            if (SUCCEEDED(font->GetFaceNames(face_names.put()))) f.style = name_from(face_names.p);
            f.face = static_cast<int>(face->GetIndex());
            found = f;
        }
    }
    for (IDWriteFontFile* file : files) if (file) file->Release();
    return found;
}

// Whether `font`'s full or PostScript name is `name`, regardless of case.
bool has_name(IDWriteFont* font, const std::wstring& name) {
    for (DWRITE_INFORMATIONAL_STRING_ID id : { DWRITE_INFORMATIONAL_STRING_FULL_NAME,
                                               DWRITE_INFORMATIONAL_STRING_POSTSCRIPT_NAME }) {
        Com<IDWriteLocalizedStrings> strings;
        BOOL exists = FALSE;
        if (FAILED(font->GetInformationalStrings(id, strings.put(), &exists)) || !exists) continue;
        for (UINT32 i = 0; i < strings->GetCount(); ++i) {
            UINT32 len = 0;
            if (FAILED(strings->GetStringLength(i, &len))) continue;
            std::wstring s(len + 1, L'\0');
            if (FAILED(strings->GetString(i, s.data(), len + 1))) continue;
            s.resize(len);
            if (_wcsicmp(s.c_str(), name.c_str()) == 0) return true;
        }
    }
    return false;
}

// The text DirectWrite's font fallback looks at: one character, in no
// particular language. (It asks through this interface rather than taking
// a string.)
class OneCharacter final : public IDWriteTextAnalysisSource {
public:
    explicit OneCharacter(std::wstring text) : text_(std::move(text)) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IDWriteTextAnalysisSource)) {
            *out = static_cast<IDWriteTextAnalysisSource*>(this);
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    // Lives on the stack for one call; nothing keeps it.
    ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE GetTextAtPosition(UINT32 pos, const WCHAR** text, UINT32* len) override {
        *text = pos < text_.size() ? text_.data() + pos : nullptr;
        *len = pos < text_.size() ? static_cast<UINT32>(text_.size()) - pos : 0;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetTextBeforePosition(UINT32 pos, const WCHAR** text, UINT32* len) override {
        *text = pos > 0 && pos <= text_.size() ? text_.data() : nullptr;
        *len = pos <= text_.size() ? pos : 0;
        return S_OK;
    }
    DWRITE_READING_DIRECTION STDMETHODCALLTYPE GetParagraphReadingDirection() override {
        return DWRITE_READING_DIRECTION_LEFT_TO_RIGHT;
    }
    HRESULT STDMETHODCALLTYPE GetLocaleName(UINT32 pos, UINT32* len, const WCHAR** locale) override {
        *locale = L"";
        *len = static_cast<UINT32>(text_.size()) - (pos < text_.size() ? pos : static_cast<UINT32>(text_.size()));
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetNumberSubstitution(UINT32 pos, UINT32* len, IDWriteNumberSubstitution** sub) override {
        *sub = nullptr;
        *len = static_cast<UINT32>(text_.size()) - (pos < text_.size() ? pos : static_cast<UINT32>(text_.size()));
        return S_OK;
    }
private:
    std::wstring text_;
};

} // namespace

std::optional<Found> find(const std::string& name) {
    IDWriteFactory2* f = factory();
    if (name.empty() || !f) return std::nullopt;
    Com<IDWriteFontCollection> fonts;
    if (FAILED(f->GetSystemFontCollection(fonts.put(), FALSE))) return std::nullopt;
    const std::wstring wname = win::widen(name);

    // A family (DirectWrite matches the name regardless of case): its most
    // regular face.
    UINT32 index = 0;
    BOOL exists = FALSE;
    if (SUCCEEDED(fonts->FindFamilyName(wname.c_str(), &index, &exists)) && exists) {
        Com<IDWriteFontFamily> family;
        Com<IDWriteFont> font;
        if (SUCCEEDED(fonts->GetFontFamily(index, family.put())) &&
            SUCCEEDED(family->GetFirstMatchingFont(DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                                   DWRITE_FONT_STYLE_NORMAL, font.put()))) {
            if (std::optional<Found> found = found_from(font.p)) return found;
        }
    }

    // A full or PostScript name: every face has to be asked.
    for (UINT32 i = 0; i < fonts->GetFontFamilyCount(); ++i) {
        Com<IDWriteFontFamily> family;
        if (FAILED(fonts->GetFontFamily(i, family.put()))) continue;
        for (UINT32 j = 0; j < family->GetFontCount(); ++j) {
            Com<IDWriteFont> font;
            if (FAILED(family->GetFont(j, font.put()))) continue;
            if (font->GetSimulations() != DWRITE_FONT_SIMULATIONS_NONE) continue;  // made up, not a face
            if (has_name(font.p, wname)) return found_from(font.p);
        }
    }
    return std::nullopt;
}

std::optional<Found> fallback_for(char32_t codepoint) {
    IDWriteFactory2* f = factory();
    if (!f) return std::nullopt;
    Com<IDWriteFontFallback> fallback;
    Com<IDWriteFontCollection> fonts;
    if (FAILED(f->GetSystemFontFallback(fallback.put())) || FAILED(f->GetSystemFontCollection(fonts.put(), FALSE))) {
        return std::nullopt;
    }
    std::wstring text;
    if (codepoint >= 0x10000) {
        const char32_t v = codepoint - 0x10000;
        text += static_cast<wchar_t>(0xD800 + (v >> 10));
        text += static_cast<wchar_t>(0xDC00 + (v & 0x3FF));
    } else {
        text += static_cast<wchar_t>(codepoint);
    }
    OneCharacter source(text);
    UINT32 mapped_length = 0;
    Com<IDWriteFont> font;
    FLOAT scale = 1.0f;
    if (FAILED(fallback->MapCharacters(&source, 0, static_cast<UINT32>(text.size()), fonts.p, nullptr,
                                       DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                                       DWRITE_FONT_STRETCH_NORMAL, &mapped_length, font.put(), &scale)) ||
        !font) {
        return std::nullopt;
    }
    BOOL has = FALSE;
    if (FAILED(font->HasCharacter(static_cast<UINT32>(codepoint), &has)) || !has) return std::nullopt;
    return found_from(font.p);
}

} // namespace system_fonts

#elif defined(__linux__)

// fontconfig, opened at run time rather than linked: it belongs to the
// system (its configuration in /etc/fonts goes with the distribution's own
// copy, so it isn't vendored), and without it sink still runs, on its
// bundled font. Its ABI has been libfontconfig.so.1 since 2.0; the few
// declarations needed are below rather than its header.

#include <dlfcn.h>
#include <strings.h>

#include <cstdlib>
#include <mutex>
#include <type_traits>

namespace system_fonts {
namespace {

struct FcPattern;
struct FcCharSet;
struct FcObjectSet;
struct FcConfig;
struct FcFontSet {
    int nfont;
    int sfont;
    FcPattern** fonts;
};
using FcBool = int;
using FcChar8 = unsigned char;
using FcChar32 = unsigned int;
constexpr int FcResultMatch = 0;
constexpr int FcMatchPattern = 0;
constexpr int FC_WEIGHT_REGULAR = 80;
constexpr int FC_SLANT_ROMAN = 0;

struct Fontconfig {
    FcBool (*Init)();
    FcPattern* (*PatternCreate)();
    void (*PatternDestroy)(FcPattern*);
    FcBool (*PatternAddString)(FcPattern*, const char*, const FcChar8*);
    FcBool (*PatternAddBool)(FcPattern*, const char*, FcBool);
    FcBool (*PatternAddCharSet)(FcPattern*, const char*, const FcCharSet*);
    int (*PatternGetString)(const FcPattern*, const char*, int, FcChar8**);
    int (*PatternGetInteger)(const FcPattern*, const char*, int, int*);
    int (*PatternGetBool)(const FcPattern*, const char*, int, FcBool*);
    int (*PatternGetCharSet)(const FcPattern*, const char*, int, FcCharSet**);
    FcObjectSet* (*ObjectSetCreate)();
    FcBool (*ObjectSetAdd)(FcObjectSet*, const char*);
    void (*ObjectSetDestroy)(FcObjectSet*);
    FcFontSet* (*FontList)(FcConfig*, FcPattern*, FcObjectSet*);
    void (*FontSetDestroy)(FcFontSet*);
    FcBool (*ConfigSubstitute)(FcConfig*, FcPattern*, int);
    void (*DefaultSubstitute)(FcPattern*);
    FcPattern* (*FontMatch)(FcConfig*, FcPattern*, int*);
    FcCharSet* (*CharSetCreate)();
    FcBool (*CharSetAddChar)(FcCharSet*, FcChar32);
    FcBool (*CharSetHasChar)(const FcCharSet*, FcChar32);
    void (*CharSetDestroy)(FcCharSet*);
};

// fontconfig, loaded and initialized on first use; null if it isn't there.
// Its calls aren't all safe from several threads at once, so they're made
// under `fc_mutex`.
std::mutex fc_mutex;

const Fontconfig* fc() {
    static const Fontconfig* loaded = [] () -> const Fontconfig* {
        void* lib = dlopen("libfontconfig.so.1", RTLD_NOW | RTLD_LOCAL);
        if (!lib) return nullptr;
        static Fontconfig f;
        bool ok = true;
        auto bind = [&](auto& fn, const char* name) {
            fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(dlsym(lib, name));
            ok = ok && fn;
        };
        bind(f.Init, "FcInit");
        bind(f.PatternCreate, "FcPatternCreate");
        bind(f.PatternDestroy, "FcPatternDestroy");
        bind(f.PatternAddString, "FcPatternAddString");
        bind(f.PatternAddBool, "FcPatternAddBool");
        bind(f.PatternAddCharSet, "FcPatternAddCharSet");
        bind(f.PatternGetString, "FcPatternGetString");
        bind(f.PatternGetInteger, "FcPatternGetInteger");
        bind(f.PatternGetBool, "FcPatternGetBool");
        bind(f.PatternGetCharSet, "FcPatternGetCharSet");
        bind(f.ObjectSetCreate, "FcObjectSetCreate");
        bind(f.ObjectSetAdd, "FcObjectSetAdd");
        bind(f.ObjectSetDestroy, "FcObjectSetDestroy");
        bind(f.FontList, "FcFontList");
        bind(f.FontSetDestroy, "FcFontSetDestroy");
        bind(f.ConfigSubstitute, "FcConfigSubstitute");
        bind(f.DefaultSubstitute, "FcDefaultSubstitute");
        bind(f.FontMatch, "FcFontMatch");
        bind(f.CharSetCreate, "FcCharSetCreate");
        bind(f.CharSetAddChar, "FcCharSetAddChar");
        bind(f.CharSetHasChar, "FcCharSetHasChar");
        bind(f.CharSetDestroy, "FcCharSetDestroy");
        if (!ok || !f.Init()) {
            dlclose(lib);
            return nullptr;
        }
        return &f;
    }();
    return loaded;
}

std::string get_string(const Fontconfig& f, const FcPattern* p, const char* object) {
    FcChar8* s = nullptr;
    if (f.PatternGetString(p, object, 0, &s) != FcResultMatch || !s) return std::string();
    return reinterpret_cast<const char*>(s);
}

int get_int(const Fontconfig& f, const FcPattern* p, const char* object, int otherwise) {
    int v = 0;
    return f.PatternGetInteger(p, object, 0, &v) == FcResultMatch ? v : otherwise;
}

std::optional<Found> found_from(const Fontconfig& f, const FcPattern* p) {
    std::string path = get_string(f, p, "file");
    if (path.empty()) return std::nullopt;
    // The index's upper 16 bits name a variable font's instance; FontManager
    // picks those itself (its named_instance), from the face.
    const int face = get_int(f, p, "index", 0) & 0xFFFF;
    return Found{ std::move(path), get_string(f, p, "family"), get_string(f, p, "style"), face };
}

// The faces whose `object` ("family", "fullname", "postscriptname") is
// `value`, which fontconfig compares regardless of case. Only scalable
// faces: sink draws at any size.
template <typename Pick>
std::optional<Found> list_where(const Fontconfig& f, const char* object, const std::string& value, Pick pick) {
    FcPattern* p = f.PatternCreate();
    f.PatternAddString(p, object, reinterpret_cast<const FcChar8*>(value.c_str()));
    f.PatternAddBool(p, "scalable", 1);
    FcObjectSet* os = f.ObjectSetCreate();
    for (const char* o : { "file", "index", "family", "style", "weight", "slant", "variable" }) f.ObjectSetAdd(os, o);
    FcFontSet* set = f.FontList(nullptr, p, os);
    f.ObjectSetDestroy(os);
    f.PatternDestroy(p);
    std::optional<Found> found;
    if (set) {
        if (const FcPattern* best = pick(set)) found = found_from(f, best);
        f.FontSetDestroy(set);
    }
    return found;
}

// How far a face is from regular upright: italic counts heavily, then
// distance from normal weight. A variable font's own pattern (as opposed to
// its named instances) has no single weight, and comes after them.
double distance_from_regular(const Fontconfig& f, const FcPattern* p) {
    double score = 0;
    if (get_int(f, p, "slant", FC_SLANT_ROMAN) != FC_SLANT_ROMAN) score += 1000;
    score += std::abs(get_int(f, p, "weight", FC_WEIGHT_REGULAR + 50) - FC_WEIGHT_REGULAR);
    FcBool variable = 0;
    if (f.PatternGetBool(p, "variable", 0, &variable) == FcResultMatch && variable) score += 1;
    return score;
}

// fontconfig's own names for the system's choice of face, which it
// configures per system and user ("monospace" is whatever the desktop's
// monospaced font is).
bool is_generic(const std::string& name) {
    for (const char* g : { "monospace", "mono", "sans-serif", "sans", "serif", "emoji", "system-ui", "math" }) {
        if (strcasecmp(name.c_str(), g) == 0) return true;
    }
    return false;
}

// What fontconfig would draw `p` with, after the system's and user's
// substitutions.
std::optional<Found> match(const Fontconfig& f, FcPattern* p) {
    f.PatternAddBool(p, "scalable", 1);
    f.ConfigSubstitute(nullptr, p, FcMatchPattern);
    f.DefaultSubstitute(p);
    int result = 0;
    FcPattern* m = f.FontMatch(nullptr, p, &result);
    if (!m) return std::nullopt;
    std::optional<Found> found = found_from(f, m);
    f.PatternDestroy(m);
    return found;
}

} // namespace

std::optional<Found> find(const std::string& name) {
    const Fontconfig* f = fc();
    if (name.empty() || !f) return std::nullopt;
    std::lock_guard<std::mutex> lock(fc_mutex);

    // A family: its most regular face.
    auto most_regular = [f](FcFontSet* set) -> const FcPattern* {
        const FcPattern* best = nullptr;
        double best_score = 0;
        for (int i = 0; i < set->nfont; ++i) {
            const double score = distance_from_regular(*f, set->fonts[i]);
            if (!best || score < best_score) { best = set->fonts[i]; best_score = score; }
        }
        return best;
    };
    if (std::optional<Found> found = list_where(*f, "family", name, most_regular)) return found;

    // A full or PostScript name.
    auto first = [](FcFontSet* set) -> const FcPattern* { return set->nfont > 0 ? set->fonts[0] : nullptr; };
    for (const char* object : { "fullname", "postscriptname" }) {
        if (std::optional<Found> found = list_where(*f, object, name, first)) return found;
    }

    // "monospace" and the like: fontconfig's choice.
    if (is_generic(name)) {
        FcPattern* p = f->PatternCreate();
        f->PatternAddString(p, "family", reinterpret_cast<const FcChar8*>(name.c_str()));
        std::optional<Found> found = match(*f, p);
        f->PatternDestroy(p);
        return found;
    }
    return std::nullopt;
}

std::optional<Found> fallback_for(char32_t codepoint) {
    const Fontconfig* f = fc();
    if (!f) return std::nullopt;
    std::lock_guard<std::mutex> lock(fc_mutex);

    // fontconfig ranks coverage of the character above the family, so this
    // is a face that has it, in the order the system prefers: the user's
    // language first for CJK, which shares codepoints between languages.
    FcCharSet* cs = f->CharSetCreate();
    f->CharSetAddChar(cs, static_cast<FcChar32>(codepoint));
    FcPattern* p = f->PatternCreate();
    f->PatternAddString(p, "family", reinterpret_cast<const FcChar8*>("monospace"));
    f->PatternAddCharSet(p, "charset", cs);
    f->PatternAddBool(p, "scalable", 1);
    f->ConfigSubstitute(nullptr, p, FcMatchPattern);
    f->DefaultSubstitute(p);
    int result = 0;
    FcPattern* m = f->FontMatch(nullptr, p, &result);
    f->PatternDestroy(p);
    f->CharSetDestroy(cs);
    if (!m) return std::nullopt;

    // When nothing has it, the match is the closest face regardless.
    std::optional<Found> found;
    FcCharSet* has = nullptr;
    if (f->PatternGetCharSet(m, "charset", 0, &has) == FcResultMatch && has &&
        f->CharSetHasChar(has, static_cast<FcChar32>(codepoint))) {
        found = found_from(*f, m);
    }
    f->PatternDestroy(m);
    return found;
}

} // namespace system_fonts

#else

namespace system_fonts {
std::optional<Found> find(const std::string&) { return std::nullopt; }
std::optional<Found> fallback_for(char32_t) { return std::nullopt; }
}

#endif
