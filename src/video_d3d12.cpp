#include "video_d3d12.hpp"

#if defined(_WIN32)

#include <windows.h>
#include <d3d12.h>

#include <iostream>

extern "C" {
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d12va.h>
}

VideoD3D12::~VideoD3D12() {
    cleanup();
}

bool VideoD3D12::init(SDL_Renderer* renderer) {
    cleanup();
    SDL_GPUDevice* gpu = SDL_GetGPURendererDevice(renderer);
    if (!gpu) return false;
    const SDL_PropertiesID props = SDL_GetGPUDeviceProperties(gpu);
    auto* device = static_cast<ID3D12Device*>(SDL_GetPointerProperty(props, "SDL.gpu.device.d3d12.device", nullptr));
    auto* queue =
        static_cast<ID3D12CommandQueue*>(SDL_GetPointerProperty(props, "SDL.gpu.device.d3d12.command_queue", nullptr));
    auto resource_of =
        reinterpret_cast<ResourceOf>(SDL_GetPointerProperty(props, "SDL.gpu.device.d3d12.texture_resource", nullptr));
    if (!device || !queue || !resource_of) return false;

    if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_)))) return false;
    event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    for (Slot& s : slots_) {
        if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s.allocator))) ||
            FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, s.allocator, nullptr,
                                             IID_PPV_ARGS(&s.list)))) {
            cleanup();
            return false;
        }
        s.list->Close();
    }
    if (!event_) {
        cleanup();
        return false;
    }
    device_ = device;
    queue_ = queue;
    resource_of_ = resource_of;
    return true;
}

void VideoD3D12::wait_for(uint64_t value) {
    if (!fence_ || value == 0 || fence_->GetCompletedValue() >= value) return;
    if (SUCCEEDED(fence_->SetEventOnCompletion(value, static_cast<HANDLE>(event_)))) {
        WaitForSingleObject(static_cast<HANDLE>(event_), 2000);
    }
}

void VideoD3D12::cleanup() {
    wait_for(fence_value_);
    for (Slot& s : slots_) {
        if (s.frame) av_frame_free(&s.frame);
        if (s.list) s.list->Release();
        if (s.allocator) s.allocator->Release();
        s = Slot{};
    }
    if (fence_) fence_->Release();
    if (event_) CloseHandle(static_cast<HANDLE>(event_));
    fence_ = nullptr;
    event_ = nullptr;
    fence_value_ = 0;
    next_ = 0;
    device_ = nullptr;
    queue_ = nullptr;
    resource_of_ = nullptr;
}

AVBufferRef* VideoD3D12::make_hw_device() {
    if (!device_) return nullptr;
    AVBufferRef* ref = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D12VA);
    if (!ref) return nullptr;
    auto* ctx = reinterpret_cast<AVHWDeviceContext*>(ref->data);
    auto* hw = static_cast<AVD3D12VADeviceContext*>(ctx->hwctx);
    hw->device = device_;
    device_->AddRef();
    // FFmpeg releases the device only of a context it made itself
    // (av_hwdevice_ctx_create); one filled in by hand gives it back here.
    ctx->free = [](AVHWDeviceContext* c) {
        auto* d = static_cast<AVD3D12VADeviceContext*>(c->hwctx);
        if (d->device) d->device->Release();
        d->device = nullptr;
    };
    // The decoder can read a frame as a reference while it's being copied,
    // from another queue; textures both may use at once have to say so.
    hw->resource_flags = D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
    if (av_hwdevice_ctx_init(ref) < 0) {
        av_buffer_unref(&ref);
        return nullptr;
    }
    return ref;
}

bool VideoD3D12::copy(AVFrame* frame, SDL_Texture* texture, int w, int h) {
    if (!queue_ || !frame || frame->format != AV_PIX_FMT_D3D12 || !frame->data[0]) return false;
    const SDL_PropertiesID tp = SDL_GetTextureProperties(texture);
    auto* y_tex = static_cast<SDL_GPUTexture*>(SDL_GetPointerProperty(tp, SDL_PROP_TEXTURE_GPU_TEXTURE_POINTER, nullptr));
    auto* uv_tex =
        static_cast<SDL_GPUTexture*>(SDL_GetPointerProperty(tp, SDL_PROP_TEXTURE_GPU_TEXTURE_UV_POINTER, nullptr));
    ID3D12Resource* y = y_tex ? resource_of_(y_tex) : nullptr;
    ID3D12Resource* uv = uv_tex ? resource_of_(uv_tex) : nullptr;
    const auto* f = reinterpret_cast<const AVD3D12VAFrame*>(frame->data[0]);
    if (!y || !uv || !f->texture) return false;

    Slot& s = slots_[next_];
    wait_for(s.done);
    if (s.frame) av_frame_free(&s.frame);
    if (FAILED(s.allocator->Reset()) || FAILED(s.list->Reset(s.allocator, nullptr))) return false;

    // The two planes of the frame (a slice of a texture array, or a texture
    // of its own) to the two textures SDL samples. SDL keeps a sampled
    // texture in ALL_SHADER_RESOURCE between passes; the frame is COMMON
    // after decoding, from which a copy's read promotes it.
    const D3D12_RESOURCE_DESC desc = f->texture->GetDesc();
    const UINT slices = desc.DepthOrArraySize;
    D3D12_RESOURCE_BARRIER to_copy[2] = {};
    ID3D12Resource* targets[2] = { y, uv };
    for (int i = 0; i < 2; ++i) {
        to_copy[i].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        to_copy[i].Transition.pResource = targets[i];
        to_copy[i].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        to_copy[i].Transition.StateBefore = D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
        to_copy[i].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    }
    s.list->ResourceBarrier(2, to_copy);
    for (UINT plane = 0; plane < 2; ++plane) {
        D3D12_TEXTURE_COPY_LOCATION dst = {};
        dst.pResource = targets[plane];
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst.SubresourceIndex = 0;
        D3D12_TEXTURE_COPY_LOCATION src = {};
        src.pResource = f->texture;
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.SubresourceIndex = static_cast<UINT>(f->subresource_index) + plane * slices;  // one mip level
        const UINT pw = plane ? static_cast<UINT>((w + 1) / 2) : static_cast<UINT>(w);
        const UINT ph = plane ? static_cast<UINT>((h + 1) / 2) : static_cast<UINT>(h);
        const D3D12_BOX box = { 0, 0, 0, pw, ph, 1 };
        s.list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
    }
    D3D12_RESOURCE_BARRIER back[2] = { to_copy[0], to_copy[1] };
    for (D3D12_RESOURCE_BARRIER& b : back) std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    s.list->ResourceBarrier(2, back);
    if (FAILED(s.list->Close())) return false;

    // After the decoder has finished the frame, and before anything SDL
    // submits after this (the frame's drawing): one queue keeps them in order.
    queue_->Wait(f->sync_ctx.fence, f->sync_ctx.fence_value);
    ID3D12CommandList* lists[] = { s.list };
    queue_->ExecuteCommandLists(1, lists);
    queue_->Signal(fence_, ++fence_value_);
    s.done = fence_value_;
    s.frame = frame;
    next_ = (next_ + 1) % kSlots;
    return true;
}

#endif
