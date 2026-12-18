#include "picture.hpp"

#include <algorithm>
#include <cctype>
#include <vector>

#if defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <ImageIO/ImageIO.h>
#elif defined(_WIN32)
#include <windows.h>
#include <propvarutil.h>
#include <shlwapi.h>
#include <wincodec.h>
#else
#include <SDL3/SDL.h>
#include <SDL3_image/SDL_image.h>
#include <lcms2.h>
#include <zlib.h>

#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#endif

namespace picture {

bool looks_like_picture(const std::string& path) {
    const size_t dot = path.rfind('.');
    if (dot == std::string::npos || path.find('/', dot) != std::string::npos) return false;
    std::string ext = path.substr(dot + 1);
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return std::tolower(c); });
    static const char* kExtensions[] = { "png", "jpg", "jpeg", "heic", "heif", "webp", "tif", "tiff",
                                         "gif", "bmp", "avif", "jxl" };
    for (const char* e : kExtensions) {
        if (ext == e) return true;
    }
    return false;
}

#if defined(__APPLE__)

namespace {

template <typename T> struct CFHolder {
    T ref = nullptr;
    explicit CFHolder(T r) : ref(r) {}
    ~CFHolder() { if (ref) CFRelease(ref); }
    CFHolder(const CFHolder&) = delete;
    CFHolder& operator=(const CFHolder&) = delete;
};

int number_property(CFDictionaryRef props, CFStringRef key, int fallback) {
    int v = fallback;
    if (CFNumberRef n = props ? static_cast<CFNumberRef>(CFDictionaryGetValue(props, key)) : nullptr) {
        CFNumberGetValue(n, kCFNumberIntType, &v);
    }
    return v;
}

CGImageSourceRef as_source(void* ref) { return static_cast<CGImageSourceRef>(ref); }

} // namespace

Source Source::from_file(const std::string& path) {
    CFHolder<CFURLRef> url(CFURLCreateFromFileSystemRepresentation(
        nullptr, reinterpret_cast<const UInt8*>(path.c_str()), static_cast<CFIndex>(path.size()), false));
    return Source(url.ref ? const_cast<void*>(static_cast<const void*>(CGImageSourceCreateWithURL(url.ref, nullptr)))
                          : nullptr);
}

Source Source::from_bytes(const std::string& bytes) {
    CFHolder<CFDataRef> data(CFDataCreate(nullptr, reinterpret_cast<const UInt8*>(bytes.data()),
                                          static_cast<CFIndex>(bytes.size())));
    return Source(data.ref ? const_cast<void*>(static_cast<const void*>(CGImageSourceCreateWithData(data.ref, nullptr)))
                           : nullptr);
}

Source::~Source() {
    if (ref_) CFRelease(as_source(ref_));
}

bool Source::ok() const {
    return ref_ && CGImageSourceGetCount(as_source(ref_)) > 0;
}

bool Source::size(int& w, int& h) const {
    if (!ok()) return false;
    CFHolder<CFDictionaryRef> props(CGImageSourceCopyPropertiesAtIndex(as_source(ref_), 0, nullptr));
    w = number_property(props.ref, kCGImagePropertyPixelWidth, 0);
    h = number_property(props.ref, kCGImagePropertyPixelHeight, 0);
    if (number_property(props.ref, kCGImagePropertyOrientation, 1) >= 5) std::swap(w, h);  // turned sideways
    return w > 0 && h > 0;
}

bool Source::decode(int max_side, Pixels& out) const {
    if (!ok() || max_side <= 0) return false;
    const void* keys[] = { kCGImageSourceCreateThumbnailFromImageAlways, kCGImageSourceCreateThumbnailWithTransform,
                           kCGImageSourceThumbnailMaxPixelSize, kCGImageSourceShouldCacheImmediately };
    CFHolder<CFNumberRef> side(CFNumberCreate(nullptr, kCFNumberIntType, &max_side));
    const void* values[] = { kCFBooleanTrue, kCFBooleanTrue, side.ref, kCFBooleanTrue };
    CFHolder<CFDictionaryRef> opts(CFDictionaryCreate(nullptr, keys, values, 4, &kCFTypeDictionaryKeyCallBacks,
                                                      &kCFTypeDictionaryValueCallBacks));
    CFHolder<CGImageRef> image(CGImageSourceCreateThumbnailAtIndex(as_source(ref_), 0, opts.ref));
    if (!image.ref) return false;
    out.w = static_cast<int>(CGImageGetWidth(image.ref));
    out.h = static_cast<int>(CGImageGetHeight(image.ref));
    if (out.w <= 0 || out.h <= 0) return false;
    out.rgba.assign(static_cast<size_t>(out.w) * out.h * 4, 0);
    CFHolder<CGColorSpaceRef> srgb(CGColorSpaceCreateWithName(kCGColorSpaceSRGB));
    CFHolder<CGContextRef> ctx(CGBitmapContextCreate(
        out.rgba.data(), out.w, out.h, 8, static_cast<size_t>(out.w) * 4, srgb.ref,
        static_cast<uint32_t>(kCGImageAlphaPremultipliedLast) | static_cast<uint32_t>(kCGBitmapByteOrder32Big)));
    if (!ctx.ref) return false;
    CGContextSetInterpolationQuality(ctx.ref, kCGInterpolationHigh);
    CGContextDrawImage(ctx.ref, CGRectMake(0, 0, out.w, out.h), image.ref);
    // Core Graphics only draws premultiplied; straight is what's wanted.
    for (size_t i = 0; i < out.rgba.size(); i += 4) {
        const unsigned a = out.rgba[i + 3];
        if (a == 0 || a == 255) continue;
        for (int c = 0; c < 3; ++c) out.rgba[i + c] = static_cast<uint8_t>(std::min(255u, out.rgba[i + c] * 255u / a));
    }
    return true;
}

#elif defined(_WIN32)

// Windows Imaging Component, the counterpart of ImageIO: JPEG, PNG, GIF,
// TIFF, BMP and ICO built in, and HEIC, WebP, AVIF and JPEG XL through the
// codecs Windows installs from the Store. ref_ holds an IWICBitmapDecoder.
// Pictures with an embedded colour profile are converted to sRGB, as ImageIO
// does (to_srgb_from_profile).

namespace {

IWICBitmapDecoder* as_decoder(void* ref) { return static_cast<IWICBitmapDecoder*>(ref); }

// COM is per thread. Pictures are opened from the main thread and from
// sinkview; whichever thread gets here first sets it up, once, and leaves it.
// RPC_E_CHANGED_MODE means the thread already chose a model, which is fine.
void ensure_com() {
    thread_local bool done = false;
    if (done) return;
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    done = true;
}

IWICImagingFactory* factory() {
    ensure_com();
    IWICImagingFactory* f = nullptr;
    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f));
    return f;
}

template <typename T> struct Com {
    T* p = nullptr;
    Com() = default;
    Com(const Com&) = delete;
    Com& operator=(const Com&) = delete;
    ~Com() { if (p) p->Release(); }
    T** put() { return &p; }
    T* operator->() const { return p; }
    explicit operator bool() const { return p != nullptr; }
};

// EXIF orientation (1-8), from whichever metadata block the format keeps it in.
int orientation(IWICBitmapFrameDecode* frame) {
    Com<IWICMetadataQueryReader> reader;
    if (FAILED(frame->GetMetadataQueryReader(reader.put())) || !reader) return 1;
    PROPVARIANT v;
    PropVariantInit(&v);
    int o = 1;
    if (SUCCEEDED(reader->GetMetadataByName(L"System.Photo.Orientation", &v)) && v.vt == VT_UI2) {
        o = v.uiVal;
    }
    PropVariantClear(&v);
    return (o >= 1 && o <= 8) ? o : 1;
}

// WIC applies the flip before the rotation.
WICBitmapTransformOptions transform_for(int o) {
    switch (o) {
        case 2: return WICBitmapTransformFlipHorizontal;
        case 3: return WICBitmapTransformRotate180;
        case 4: return WICBitmapTransformFlipVertical;
        case 5: return static_cast<WICBitmapTransformOptions>(WICBitmapTransformRotate270 | WICBitmapTransformFlipHorizontal);
        case 6: return WICBitmapTransformRotate90;
        case 7: return static_cast<WICBitmapTransformOptions>(WICBitmapTransformRotate90 | WICBitmapTransformFlipHorizontal);
        case 8: return WICBitmapTransformRotate270;
        default: return WICBitmapTransformRotate0;
    }
}

// `source` (the frame, scaled and turned) in sRGB, converted from the frame's
// embedded colour profile; nullptr to leave it as it is, when there's no
// profile, the picture is CMYK, or WIC can't use the profile. WIC's format
// converter doesn't colour-manage, so a Display P3 picture came out less
// saturated than on macOS. The transform works in 32-bit BGRA. `to_bgra` and
// `transform` hold what the returned source is made of.
IWICBitmapSource* to_srgb_from_profile(IWICImagingFactory* f, IWICBitmapFrameDecode* frame, IWICBitmapSource* source,
                                       Com<IWICFormatConverter>& to_bgra, Com<IWICColorTransform>& transform) {
    WICPixelFormatGUID format;
    if (FAILED(frame->GetPixelFormat(&format)) || format == GUID_WICPixelFormat32bppCMYK ||
        format == GUID_WICPixelFormat64bppCMYK || format == GUID_WICPixelFormat40bppCMYKAlpha ||
        format == GUID_WICPixelFormat80bppCMYKAlpha) {
        return nullptr;
    }
    UINT count = 0;
    if (FAILED(frame->GetColorContexts(0, nullptr, &count)) || count == 0) return nullptr;
    std::vector<IWICColorContext*> contexts(count, nullptr);
    bool made = true;
    for (IWICColorContext*& c : contexts) made = made && SUCCEEDED(f->CreateColorContext(&c));
    IWICBitmapSource* result = nullptr;
    UINT got = 0;
    if (made && SUCCEEDED(frame->GetColorContexts(count, contexts.data(), &got))) {
        IWICColorContext* profile = nullptr;
        for (UINT i = 0; i < got && !profile; ++i) {
            WICColorContextType type;
            if (SUCCEEDED(contexts[i]->GetType(&type)) && type == WICColorContextProfile) profile = contexts[i];
        }
        Com<IWICColorContext> srgb;
        if (profile && SUCCEEDED(f->CreateColorContext(srgb.put())) &&
            SUCCEEDED(srgb->InitializeFromExifColorSpace(1)) &&  // 1: sRGB
            SUCCEEDED(f->CreateFormatConverter(to_bgra.put())) &&
            SUCCEEDED(to_bgra->Initialize(source, GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0.0,
                                          WICBitmapPaletteTypeCustom)) &&
            SUCCEEDED(f->CreateColorTransformer(transform.put())) &&
            SUCCEEDED(transform->Initialize(to_bgra.p, profile, srgb.p, GUID_WICPixelFormat32bppBGRA))) {
            result = transform.p;
        }
    }
    for (IWICColorContext* c : contexts) {
        if (c) c->Release();
    }
    return result;
}

} // namespace

Source Source::from_file(const std::string& path) {
    Com<IWICImagingFactory> f;
    f.p = factory();
    if (!f) return Source(nullptr);
    std::wstring wpath(static_cast<size_t>(MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0)), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wpath.data(), static_cast<int>(wpath.size()));
    IWICBitmapDecoder* decoder = nullptr;
    if (FAILED(f->CreateDecoderFromFilename(wpath.c_str(), nullptr, GENERIC_READ,
                                            WICDecodeMetadataCacheOnDemand, &decoder))) {
        return Source(nullptr);
    }
    return Source(decoder);
}

Source Source::from_bytes(const std::string& bytes) {
    Com<IWICImagingFactory> f;
    f.p = factory();
    if (!f || bytes.empty()) return Source(nullptr);
    // A stream over its own copy: the decoder reads lazily, after `bytes`
    // may be gone.
    IStream* stream = SHCreateMemStream(reinterpret_cast<const BYTE*>(bytes.data()), static_cast<UINT>(bytes.size()));
    if (!stream) return Source(nullptr);
    IWICBitmapDecoder* decoder = nullptr;
    const HRESULT hr = f->CreateDecoderFromStream(stream, nullptr, WICDecodeMetadataCacheOnDemand, &decoder);
    stream->Release();  // the decoder holds its own reference
    return Source(SUCCEEDED(hr) ? decoder : nullptr);
}

Source::~Source() {
    if (ref_) as_decoder(ref_)->Release();
}

bool Source::ok() const {
    UINT count = 0;
    return ref_ && SUCCEEDED(as_decoder(ref_)->GetFrameCount(&count)) && count > 0;
}

bool Source::size(int& w, int& h) const {
    if (!ok()) return false;
    Com<IWICBitmapFrameDecode> frame;
    UINT fw = 0, fh = 0;
    if (FAILED(as_decoder(ref_)->GetFrame(0, frame.put())) || FAILED(frame->GetSize(&fw, &fh))) return false;
    w = static_cast<int>(fw);
    h = static_cast<int>(fh);
    if (orientation(frame.p) >= 5) std::swap(w, h);  // turned sideways
    return w > 0 && h > 0;
}

bool Source::decode(int max_side, Pixels& out) const {
    if (!ok() || max_side <= 0) return false;
    Com<IWICImagingFactory> f;
    f.p = factory();
    Com<IWICBitmapFrameDecode> frame;
    if (!f || FAILED(as_decoder(ref_)->GetFrame(0, frame.put()))) return false;
    UINT fw = 0, fh = 0;
    if (FAILED(frame->GetSize(&fw, &fh)) || fw == 0 || fh == 0) return false;

    // Scaled down to fit, never up -- like ImageIO's thumbnail.
    IWICBitmapSource* current = frame.p;
    Com<IWICBitmapScaler> scaler;
    const UINT longest = std::max(fw, fh);
    if (longest > static_cast<UINT>(max_side)) {
        const double k = static_cast<double>(max_side) / longest;
        const UINT sw = std::max(1u, static_cast<UINT>(fw * k + 0.5));
        const UINT sh = std::max(1u, static_cast<UINT>(fh * k + 0.5));
        if (FAILED(f->CreateBitmapScaler(scaler.put())) ||
            FAILED(scaler->Initialize(current, sw, sh, WICBitmapInterpolationModeHighQualityCubic))) {
            return false;
        }
        current = scaler.p;
    }
    Com<IWICBitmapFlipRotator> rotator;
    const WICBitmapTransformOptions transform = transform_for(orientation(frame.p));
    if (transform != WICBitmapTransformRotate0) {
        if (FAILED(f->CreateBitmapFlipRotator(rotator.put())) || FAILED(rotator->Initialize(current, transform))) {
            return false;
        }
        current = rotator.p;
    }
    // To sRGB from the picture's own colour profile, as ImageIO does on macOS.
    Com<IWICFormatConverter> to_bgra;
    Com<IWICColorTransform> to_srgb;
    if (IWICBitmapSource* managed = to_srgb_from_profile(f.p, frame.p, current, to_bgra, to_srgb)) current = managed;
    // Straight (not premultiplied) RGBA, which is what's wanted.
    Com<IWICFormatConverter> converter;
    if (FAILED(f->CreateFormatConverter(converter.put())) ||
        FAILED(converter->Initialize(current, GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, nullptr, 0.0,
                                     WICBitmapPaletteTypeCustom))) {
        return false;
    }
    UINT ow = 0, oh = 0;
    if (FAILED(converter->GetSize(&ow, &oh)) || ow == 0 || oh == 0) return false;
    out.w = static_cast<int>(ow);
    out.h = static_cast<int>(oh);
    out.rgba.assign(static_cast<size_t>(ow) * oh * 4, 0);
    return SUCCEEDED(converter->CopyPixels(nullptr, ow * 4, static_cast<UINT>(out.rgba.size()), out.rgba.data()));
}

#else

// Linux has no system decoder to ask, so: SDL3_image, vendored, decodes PNG,
// JPEG, GIF (its first frame) and BMP; the EXIF orientation and the colour
// profile are read from the file here, and the profile is applied with lcms2
// (vendor/build_lcms2.sh). HEIC, WebP, AVIF, JPEG XL and TIFF need decoders
// sink doesn't bring yet. ref_ holds a Data.

namespace {

enum class Kind { None, Png, Jpeg, Gif, Bmp };

struct Data {
    std::string bytes;
    Kind kind = Kind::None;
    int w = 0, h = 0;      // as stored, before turning
    int orientation = 1;   // EXIF, 1-8
    std::string icc;       // the embedded colour profile, if any
};

Data* as_data(void* ref) { return static_cast<Data*>(ref); }

uint16_t be16(const unsigned char* p) { return static_cast<uint16_t>(p[0] << 8 | p[1]); }
uint32_t be32(const unsigned char* p) {
    return static_cast<uint32_t>(p[0]) << 24 | static_cast<uint32_t>(p[1]) << 16 | static_cast<uint32_t>(p[2]) << 8 | p[3];
}
uint16_t le16(const unsigned char* p) { return static_cast<uint16_t>(p[1] << 8 | p[0]); }
uint32_t le32(const unsigned char* p) {
    return static_cast<uint32_t>(p[3]) << 24 | static_cast<uint32_t>(p[2]) << 16 | static_cast<uint32_t>(p[1]) << 8 | p[0];
}

// The orientation tag (0x0112) in an EXIF block's TIFF structure, or 1.
int exif_orientation(const unsigned char* t, size_t n) {
    if (n < 8) return 1;
    const bool le = t[0] == 'I' && t[1] == 'I';
    if (!le && !(t[0] == 'M' && t[1] == 'M')) return 1;
    auto u16 = [&](size_t at) { return le ? le16(t + at) : be16(t + at); };
    auto u32 = [&](size_t at) { return le ? le32(t + at) : be32(t + at); };
    const size_t ifd = u32(4);
    if (ifd > n - 2 || ifd < 8) return 1;
    const size_t count = u16(ifd);
    for (size_t i = 0; i < count; ++i) {
        const size_t e = ifd + 2 + i * 12;
        if (e + 12 > n) break;
        if (u16(e) == 0x0112 && u16(e + 2) == 3) {  // SHORT
            const int o = u16(e + 8);
            return o >= 1 && o <= 8 ? o : 1;
        }
    }
    return 1;
}

// zlib's stream, as PNG's iCCP chunk keeps the profile. Profiles are small;
// anything past 16 MB isn't one.
std::string inflate_all(const unsigned char* p, size_t n) {
    z_stream z{};
    if (inflateInit(&z) != Z_OK) return std::string();
    z.next_in = const_cast<Bytef*>(p);
    z.avail_in = static_cast<uInt>(n);
    std::string out;
    unsigned char buf[16384];
    int r = Z_OK;
    while (r == Z_OK && out.size() < (16u << 20)) {
        z.next_out = buf;
        z.avail_out = sizeof(buf);
        r = inflate(&z, Z_NO_FLUSH);
        out.append(reinterpret_cast<char*>(buf), sizeof(buf) - z.avail_out);
    }
    inflateEnd(&z);
    return r == Z_STREAM_END ? out : std::string();
}

void read_png(Data& d) {
    const auto* b = reinterpret_cast<const unsigned char*>(d.bytes.data());
    const size_t n = d.bytes.size();
    if (n < 24 || std::memcmp(b + 12, "IHDR", 4) != 0) return;
    d.w = static_cast<int>(be32(b + 16));
    d.h = static_cast<int>(be32(b + 20));
    for (size_t at = 8; at + 8 <= n;) {
        const size_t len = be32(b + at);
        const unsigned char* type = b + at + 4;
        const unsigned char* body = b + at + 8;
        if (len > n - at - 8) break;
        if (std::memcmp(type, "IDAT", 4) == 0 || std::memcmp(type, "IEND", 4) == 0) break;  // both come before pixels
        if (std::memcmp(type, "eXIf", 4) == 0) d.orientation = exif_orientation(body, len);
        if (std::memcmp(type, "iCCP", 4) == 0) {
            const void* nul = std::memchr(body, 0, std::min<size_t>(len, 80));
            if (nul) {
                const size_t skip = static_cast<size_t>(static_cast<const unsigned char*>(nul) - body) + 2;  // name, NUL, method
                if (skip < len) d.icc = inflate_all(body + skip, len - skip);
            }
        }
        at += 12 + len;
    }
}

void read_jpeg(Data& d) {
    const auto* b = reinterpret_cast<const unsigned char*>(d.bytes.data());
    const size_t n = d.bytes.size();
    std::map<int, std::string> icc_parts;  // ICC profiles span APP2 segments, numbered
    for (size_t at = 2; at + 4 <= n;) {
        if (b[at] != 0xFF) break;
        const unsigned char marker = b[at + 1];
        if (marker == 0xFF) { ++at; continue; }  // fill
        if (marker == 0xD8 || (marker >= 0xD0 && marker <= 0xD7) || marker == 0x01) { at += 2; continue; }
        if (marker == 0xD9 || marker == 0xDA) break;  // the end, or the pixels
        const size_t len = be16(b + at + 2);
        if (len < 2 || len > n - at - 2) break;
        const unsigned char* body = b + at + 4;
        const size_t body_len = len - 2;
        if (marker == 0xE1 && body_len > 6 && std::memcmp(body, "Exif\0\0", 6) == 0) {
            d.orientation = exif_orientation(body + 6, body_len - 6);
        } else if (marker == 0xE2 && body_len > 14 && std::memcmp(body, "ICC_PROFILE\0", 12) == 0) {
            icc_parts[body[12]] = std::string(reinterpret_cast<const char*>(body + 14), body_len - 14);
        } else if (marker >= 0xC0 && marker <= 0xCF && marker != 0xC4 && marker != 0xC8 && marker != 0xCC &&
                   body_len >= 5) {
            d.h = be16(body + 1);
            d.w = be16(body + 3);
        }
        at += 2 + len;
    }
    for (const auto& [seq, part] : icc_parts) d.icc += part;
}

void read_header(Data& d) {
    const auto* b = reinterpret_cast<const unsigned char*>(d.bytes.data());
    const size_t n = d.bytes.size();
    if (n >= 8 && std::memcmp(b, "\x89PNG\r\n\x1a\n", 8) == 0) {
        d.kind = Kind::Png;
        read_png(d);
    } else if (n >= 3 && b[0] == 0xFF && b[1] == 0xD8 && b[2] == 0xFF) {
        d.kind = Kind::Jpeg;
        read_jpeg(d);
    } else if (n >= 10 && (std::memcmp(b, "GIF87a", 6) == 0 || std::memcmp(b, "GIF89a", 6) == 0)) {
        d.kind = Kind::Gif;
        d.w = le16(b + 6);
        d.h = le16(b + 8);
    } else if (n >= 26 && b[0] == 'B' && b[1] == 'M') {
        d.kind = Kind::Bmp;
        d.w = static_cast<int>(le32(b + 18));
        d.h = std::abs(static_cast<int>(le32(b + 22)));  // negative: stored top down
    }
    if (d.w <= 0 || d.h <= 0) d.kind = Kind::None;
}

// Converts straight RGBA in place from `icc` to sRGB. Only RGB profiles: a
// grey or CMYK one describes data the decoder has already made RGB.
void to_srgb(const std::string& icc, std::vector<uint8_t>& rgba, int w, int h) {
    if (icc.empty()) return;
    cmsHPROFILE from = cmsOpenProfileFromMem(icc.data(), static_cast<cmsUInt32Number>(icc.size()));
    if (!from) return;
    if (cmsGetColorSpace(from) == cmsSigRgbData) {
        cmsHPROFILE srgb = cmsCreate_sRGBProfile();
        cmsHTRANSFORM t = cmsCreateTransform(from, TYPE_RGBA_8, srgb, TYPE_RGBA_8, INTENT_PERCEPTUAL,
                                             cmsFLAGS_COPY_ALPHA);
        if (t) {
            cmsDoTransform(t, rgba.data(), rgba.data(), static_cast<cmsUInt32Number>(w) * h);
            cmsDeleteTransform(t);
        }
        cmsCloseProfile(srgb);
    }
    cmsCloseProfile(from);
}

// Scaled down to fit `max_side`, never up, each pixel the average of the
// ones it covers (weighted by alpha, so clear pixels don't darken edges) --
// a box filter, which for shrinking is as good as a cubic.
void shrink_to_fit(Pixels& p, int max_side) {
    const int longest = std::max(p.w, p.h);
    if (longest <= max_side) return;
    const double k = static_cast<double>(max_side) / longest;
    const int nw = std::max(1, static_cast<int>(p.w * k + 0.5));
    const int nh = std::max(1, static_cast<int>(p.h * k + 0.5));
    std::vector<uint8_t> out(static_cast<size_t>(nw) * nh * 4);
    const double sx = static_cast<double>(p.w) / nw, sy = static_cast<double>(p.h) / nh;
    for (int y = 0; y < nh; ++y) {
        const double y0 = y * sy, y1 = (y + 1) * sy;
        for (int x = 0; x < nw; ++x) {
            const double x0 = x * sx, x1 = (x + 1) * sx;
            double r = 0, g = 0, b = 0, a = 0, area = 0;
            for (int iy = static_cast<int>(y0); iy < std::min(p.h, static_cast<int>(std::ceil(y1))); ++iy) {
                const double wy = std::min(y1, iy + 1.0) - std::max(y0, static_cast<double>(iy));
                for (int ix = static_cast<int>(x0); ix < std::min(p.w, static_cast<int>(std::ceil(x1))); ++ix) {
                    const double wgt = wy * (std::min(x1, ix + 1.0) - std::max(x0, static_cast<double>(ix)));
                    const uint8_t* px = &p.rgba[(static_cast<size_t>(iy) * p.w + ix) * 4];
                    const double pa = px[3] * wgt;
                    r += px[0] * pa;
                    g += px[1] * pa;
                    b += px[2] * pa;
                    a += pa;
                    area += wgt;
                }
            }
            uint8_t* o = &out[(static_cast<size_t>(y) * nw + x) * 4];
            if (a > 0) {
                o[0] = static_cast<uint8_t>(std::lround(r / a));
                o[1] = static_cast<uint8_t>(std::lround(g / a));
                o[2] = static_cast<uint8_t>(std::lround(b / a));
            }
            o[3] = static_cast<uint8_t>(std::lround(area > 0 ? a / area : 0));
        }
    }
    p.rgba = std::move(out);
    p.w = nw;
    p.h = nh;
}

// Turned upright from EXIF orientation `o`: 2-4 mirror or turn it half way,
// 5-8 turn it sideways (and 5 and 7 mirror it too).
void turn_upright(Pixels& p, int o) {
    if (o <= 1 || o > 8) return;
    const int w = p.w, h = p.h;
    const bool sideways = o >= 5;
    const int nw = sideways ? h : w, nh = sideways ? w : h;
    std::vector<uint8_t> out(p.rgba.size());
    for (int y = 0; y < nh; ++y) {
        for (int x = 0; x < nw; ++x) {
            int sx = x, sy = y;  // where this pixel comes from
            switch (o) {
                case 2: sx = w - 1 - x; break;
                case 3: sx = w - 1 - x; sy = h - 1 - y; break;
                case 4: sy = h - 1 - y; break;
                case 5: sx = y; sy = x; break;
                case 6: sx = y; sy = h - 1 - x; break;
                case 7: sx = w - 1 - y; sy = h - 1 - x; break;
                case 8: sx = w - 1 - y; sy = x; break;
            }
            std::memcpy(&out[(static_cast<size_t>(y) * nw + x) * 4], &p.rgba[(static_cast<size_t>(sy) * w + sx) * 4], 4);
        }
    }
    p.rgba = std::move(out);
    p.w = nw;
    p.h = nh;
}

} // namespace

Source Source::from_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return Source(nullptr);
    std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    Data* d = new Data;
    d->bytes = std::move(bytes);
    read_header(*d);
    return Source(d);
}

Source Source::from_bytes(const std::string& bytes) {
    Data* d = new Data;
    d->bytes = bytes;
    read_header(*d);
    return Source(d);
}

Source::~Source() {
    delete as_data(ref_);
}

bool Source::ok() const {
    return ref_ && as_data(ref_)->kind != Kind::None;
}

bool Source::size(int& w, int& h) const {
    if (!ok()) return false;
    const Data& d = *as_data(ref_);
    w = d.w;
    h = d.h;
    if (d.orientation >= 5) std::swap(w, h);  // turned sideways
    return true;
}

bool Source::decode(int max_side, Pixels& out) const {
    if (!ok() || max_side <= 0) return false;
    const Data& d = *as_data(ref_);
    static const char* kTypes[] = { "", "PNG", "JPG", "GIF", "BMP" };
    SDL_IOStream* io = SDL_IOFromConstMem(d.bytes.data(), d.bytes.size());
    if (!io) return false;
    SDL_Surface* decoded = IMG_LoadTyped_IO(io, true, kTypes[static_cast<int>(d.kind)]);
    if (!decoded) return false;
    SDL_Surface* rgba = SDL_ConvertSurface(decoded, SDL_PIXELFORMAT_RGBA32);  // R, G, B, A in memory
    SDL_DestroySurface(decoded);
    if (!rgba) return false;
    out.w = rgba->w;
    out.h = rgba->h;
    out.rgba.resize(static_cast<size_t>(out.w) * out.h * 4);
    for (int y = 0; y < out.h; ++y) {
        std::memcpy(&out.rgba[static_cast<size_t>(y) * out.w * 4],
                    static_cast<const uint8_t*>(rgba->pixels) + static_cast<size_t>(y) * rgba->pitch,
                    static_cast<size_t>(out.w) * 4);
    }
    SDL_DestroySurface(rgba);

    to_srgb(d.icc, out.rgba, out.w, out.h);
    shrink_to_fit(out, max_side);
    turn_upright(out, d.orientation);
    return out.w > 0 && out.h > 0;
}

#endif

} // namespace picture
