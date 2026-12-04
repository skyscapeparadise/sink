#pragma once

// Video frames from the decoder to the screen without leaving the GPU, on
// Windows. FFmpeg decodes with D3D12VA on the renderer's own Direct3D 12
// device, and each frame's two planes (Y, then the interleaved UV) are copied
// into the video texture's on SDL's queue, so a frame is never read back to
// the CPU and uploaded again, as it was through D3D11VA. SDL exposes the
// device, queue and textures through a local patch
// (vendor/patches/sdl3-gpu-video-interop.patch).

#if defined(_WIN32)

#include <SDL3/SDL.h>

#include <cstdint>

extern "C" {
#include <libavutil/buffer.h>
#include <libavutil/frame.h>
}

struct ID3D12Device;
struct ID3D12CommandQueue;
struct ID3D12Fence;
struct ID3D12CommandAllocator;
struct ID3D12GraphicsCommandList;
struct ID3D12Resource;

class VideoD3D12 {
public:
    VideoD3D12() = default;
    ~VideoD3D12();
    VideoD3D12(const VideoD3D12&) = delete;
    VideoD3D12& operator=(const VideoD3D12&) = delete;

    // For `renderer`'s device; false (and nothing to clean up) when it isn't
    // Direct3D 12 or SDL wasn't built with the patch.
    bool init(SDL_Renderer* renderer);
    // Waits for copies in flight, then lets go of everything.
    void cleanup();
    bool ready() const { return queue_ != nullptr; }

    // A D3D12VA device context on the renderer's device, for the decoder;
    // nullptr if FFmpeg won't make one.
    AVBufferRef* make_hw_device();

    // Copies `frame` (AV_PIX_FMT_D3D12) into `texture`'s planes, `w` by `h`,
    // and takes the frame, keeping it until the copy is done. False if the
    // texture has no GPU planes or the frame isn't one this can copy.
    bool copy(AVFrame* frame, SDL_Texture* texture, int w, int h);

private:
    using ResourceOf = ID3D12Resource* (*)(SDL_GPUTexture*);
    static constexpr int kSlots = 3;
    struct Slot {
        ID3D12CommandAllocator* allocator = nullptr;
        ID3D12GraphicsCommandList* list = nullptr;
        uint64_t done = 0;        // the fence value the copy signals
        AVFrame* frame = nullptr; // held until then
    };

    void wait_for(uint64_t value);

    ID3D12Device* device_ = nullptr;          // borrowed from SDL
    ID3D12CommandQueue* queue_ = nullptr;     // borrowed from SDL
    ResourceOf resource_of_ = nullptr;
    ID3D12Fence* fence_ = nullptr;
    void* event_ = nullptr;
    uint64_t fence_value_ = 0;
    Slot slots_[kSlots];
    int next_ = 0;
};

#endif
