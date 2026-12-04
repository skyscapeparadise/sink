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

Source Source::from_file(const std::string&) { return Source(nullptr); }
Source Source::from_bytes(const std::string&) { return Source(nullptr); }
Source::~Source() {}
bool Source::ok() const { return false; }
bool Source::size(int&, int&) const { return false; }
bool Source::decode(int, Pixels&) const { return false; }

#endif

} // namespace picture
