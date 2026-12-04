#include "gpu_shader.hpp"

#include "user_shader.hpp"

#include <iterator>
#include <map>
#include <mutex>
#include <utility>

#if defined(_WIN32)
#include "win_util.hpp"

#include <objbase.h>  // COM, which WIN32_LEAN_AND_MEAN leaves out
#include <oleauto.h>  // BSTR
#include <dxcapi.h>
#endif

namespace gpu_shader {

namespace {

#if defined(_WIN32)
// HLSL to DXIL, through Microsoft's shader compiler (dxcompiler.dll, with
// dxil.dll to sign the result), which sink carries beside sink.exe. It has
// to be DXIL: SDL's own shaders on Direct3D 12 are, and Direct3D won't put
// a DXIL vertex shader and an older DXBC fragment shader in one pipeline
// (it accepts the shader, then draws nothing with it).
DxcCreateInstanceProc dxc_create() {
    static DxcCreateInstanceProc create = [] {
        // By full path, so it's sink's copy, and dxil.dll is found beside it.
        const std::wstring path = win::widen(win::executable_dir() + "\\dxcompiler.dll");
        HMODULE dll = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        return dll ? reinterpret_cast<DxcCreateInstanceProc>(GetProcAddress(dll, "DxcCreateInstance")) : nullptr;
    }();
    return create;
}

bool hlsl_to_dxil(const std::string& hlsl, std::string* dxil, std::string* error) {
    DxcCreateInstanceProc create = dxc_create();
    if (!create) {
        *error = "dxcompiler.dll is missing from beside sink.exe";
        return false;
    }
    IDxcCompiler3* compiler = nullptr;
    if (FAILED(create(CLSID_DxcCompiler, __uuidof(IDxcCompiler3), reinterpret_cast<void**>(&compiler)))) {
        *error = "Direct3D's shader compiler didn't start";
        return false;
    }
    DxcBuffer source = { hlsl.data(), hlsl.size(), DXC_CP_UTF8 };
    // Shader model 6.0, as SDL's own shaders are.
    LPCWSTR args[] = { L"-E", L"main", L"-T", L"ps_6_0", L"-O3" };
    IDxcResult* result = nullptr;
    HRESULT hr = compiler->Compile(&source, args, static_cast<UINT32>(std::size(args)), nullptr,
                                   __uuidof(IDxcResult), reinterpret_cast<void**>(&result));
    compiler->Release();
    if (SUCCEEDED(hr) && result) result->GetStatus(&hr);
    bool ok = false;
    if (SUCCEEDED(hr) && result) {
        IDxcBlob* object = nullptr;
        if (SUCCEEDED(result->GetOutput(DXC_OUT_OBJECT, __uuidof(IDxcBlob), reinterpret_cast<void**>(&object),
                                        nullptr)) && object && object->GetBufferSize() > 0) {
            dxil->assign(static_cast<const char*>(object->GetBufferPointer()), object->GetBufferSize());
            ok = true;
        }
        if (object) object->Release();
    }
    if (!ok) {
        *error = "Direct3D's shader compiler failed";
        IDxcBlobUtf8* messages = nullptr;
        if (result && SUCCEEDED(result->GetOutput(DXC_OUT_ERRORS, __uuidof(IDxcBlobUtf8),
                                                  reinterpret_cast<void**>(&messages), nullptr)) &&
            messages && messages->GetStringLength() > 0) {
            *error = std::string(messages->GetStringPointer(), messages->GetStringLength());
            while (!error->empty() && (error->back() == '\n' || error->back() == '\r')) error->pop_back();
        }
        if (messages) messages->Release();
    }
    if (result) result->Release();
    return ok;
}
#endif

// What the device gets: the code, in which format, with which entry point.
struct Code {
    SDL_GPUShaderFormat format = SDL_GPU_SHADERFORMAT_INVALID;
    std::string bytes;
    const char* entry = "main";
};

bool translate(SDL_GPUShaderFormat formats, const std::vector<uint32_t>& spirv, Code* out, std::string* error) {
    if (formats & SDL_GPU_SHADERFORMAT_SPIRV) {
        out->format = SDL_GPU_SHADERFORMAT_SPIRV;
        out->bytes.assign(reinterpret_cast<const char*>(spirv.data()), spirv.size() * sizeof(uint32_t));
        out->entry = "main";
        return true;
    }
    if (formats & SDL_GPU_SHADERFORMAT_MSL) {
        out->bytes = user_shader::spirv_to_msl(spirv, error);
        out->format = SDL_GPU_SHADERFORMAT_MSL;
        out->entry = "main0";
        return !out->bytes.empty();
    }
#if defined(_WIN32)
    if (formats & SDL_GPU_SHADERFORMAT_DXIL) {
        const std::string hlsl = user_shader::spirv_to_hlsl(spirv, error);
        if (hlsl.empty()) return false;
        out->format = SDL_GPU_SHADERFORMAT_DXIL;
        out->entry = "main";
        return hlsl_to_dxil(hlsl, &out->bytes, error);
    }
#endif
    *error = "the GPU takes no shader format sink can make";
    return false;
}

SDL_GPUShader* make(SDL_GPUDevice* device, const Code& code, Uint32 num_samplers, Uint32 num_uniform_buffers,
                    std::string* error) {
    SDL_GPUShaderCreateInfo info;
    SDL_zero(info);
    info.format = code.format;
    info.code = reinterpret_cast<const Uint8*>(code.bytes.data());
    info.code_size = code.bytes.size();
    info.entrypoint = code.entry;
    info.stage = SDL_GPU_SHADERSTAGE_FRAGMENT;
    info.num_samplers = num_samplers;
    info.num_uniform_buffers = num_uniform_buffers;
    SDL_GPUShader* shader = SDL_CreateGPUShader(device, &info);
    if (!shader) *error = SDL_GetError();
    return shader;
}

} // namespace

float target_sdr_white(SDL_Renderer* renderer) {
    if (SDL_Texture* target = SDL_GetRenderTarget(renderer)) {
        return SDL_GetFloatProperty(SDL_GetTextureProperties(target), SDL_PROP_TEXTURE_SDR_WHITE_POINT_FLOAT, 1.0f);
    }
    return SDL_GetFloatProperty(SDL_GetRendererProperties(renderer), SDL_PROP_RENDERER_SDR_WHITE_POINT_FLOAT, 1.0f);
}

SDL_GPUShader* create_fragment(SDL_GPUDevice* device, const std::vector<uint32_t>& spirv, Uint32 num_samplers,
                               Uint32 num_uniform_buffers, std::string* error) {
    if (!device) {
        *error = "no GPU device";
        return nullptr;
    }
    Code code;
    if (!translate(SDL_GetGPUShaderFormats(device), spirv, &code, error)) return nullptr;
    return make(device, code, num_samplers, num_uniform_buffers, error);
}

SDL_GPUShader* create_fragment_from_glsl(SDL_GPUDevice* device, const char* glsl, const char* name,
                                         Uint32 num_samplers, Uint32 num_uniform_buffers, std::string* error) {
    if (!device) {
        *error = "no GPU device";
        return nullptr;
    }
    // Compiling (Direct3D's compiler especially) takes long enough to feel
    // in every new window and tab, and the result never changes.
    static std::mutex mutex;
    static std::map<std::pair<std::string, SDL_GPUShaderFormat>, Code> cache;
    const SDL_GPUShaderFormat formats = SDL_GetGPUShaderFormats(device);
    Code code;
    {
        std::lock_guard<std::mutex> lock(mutex);
        auto it = cache.find({ name, formats });
        if (it != cache.end()) {
            code = it->second;
        } else {
            std::vector<uint32_t> spirv;
            if (!user_shader::glsl_to_spirv(glsl, name, &spirv, error)) return nullptr;
            if (!translate(formats, spirv, &code, error)) return nullptr;
            cache.emplace(std::make_pair(std::string(name), formats), code);
        }
    }
    return make(device, code, num_samplers, num_uniform_buffers, error);
}

} // namespace gpu_shader
