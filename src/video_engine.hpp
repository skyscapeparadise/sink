#pragma once

#include <SDL3/SDL.h>
#include <string>
#include <thread>
#include <mutex>
#include <queue>
#include <atomic>
#include <vector>

#include "hlg_video.hpp"
#include "video_d3d12.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/pixdesc.h>
#include <libavutil/hwcontext.h>
#include <libswscale/swscale.h>
}

class VideoEngine {
public:
    VideoEngine();
    ~VideoEngine();

    // Open video, initialize FFmpeg contexts, detect HDR, and create the texture
    bool open_video(SDL_Renderer* renderer, const std::string& filepath);
    void close_video();

    // Start / stop decoding playback clocks
    void start();
    void stop();

    // Synchronize frame rates and upload decoded frames to the GPU texture
    void update_frame(SDL_Renderer* renderer, float dt);

    SDL_Texture* get_texture() const { return texture_; }
    bool is_hdr() const { return is_hdr_; }
    // For an HLG video, what draws the texture (see hlg_video.hpp); else null.
    HlgVideo* hlg() { return hlg_active_ ? &hlg_ : nullptr; }
    bool has_rendered_first_frame() const { return first_frame_rendered_; }

    // Frame capture (SINK_CAPTURE_DIR, see main.cpp): each update_frame()
    // shows the next decoded frame, whatever the time, so every frame of the
    // video is drawn exactly once, in order. step_pts() is the shown frame's
    // time in seconds, or -1 if none came.
    void set_step_frames(bool on) { step_frames_ = on; }
    double step_pts() const { return step_pts_; }

    int get_width() const { return width_; }
    int get_height() const { return height_; }

private:
    std::string filepath_;
    SDL_Texture* texture_ = nullptr;
    
    // FFmpeg demux/decode contexts
    AVFormatContext* format_ctx_ = nullptr;
    AVCodecContext* codec_ctx_ = nullptr;
    int video_stream_index_ = -1;
    
    int width_ = 0;
    int height_ = 0;
    double time_base_ = 0.0;
    bool is_hdr_ = false;

    // True when the source is more than 8 bits per component, in which case
    // frames are kept as P010 (10-bit, Y + interleaved UV) all the way to the
    // texture. Previously every frame was converted to 8-bit YUV420P, which
    // silently truncated HDR content to 8 bits while the texture was still
    // being told it was PQ/HLG with 4x headroom -- stretching 256 levels over
    // a range meant for 1024 and banding the result.
    bool use_p010_ = false;

    // HLG needs sink's own decoding: SDL decodes all P010 as PQ.
    bool is_hlg_ = false;
    HlgVideo hlg_;
    bool hlg_active_ = false;

    // Asynchronous decoding thread
    std::thread decode_thread_;
    std::atomic<bool> running_{false};
    std::atomic<bool> eof_{false};
    std::atomic<bool> first_frame_rendered_{false};

    // Thread-safe decoded frame queue
    std::mutex queue_mutex_;
    std::queue<AVFrame*> frame_queue_;
    size_t max_queue_size_ = 10;

    // Windows: decoded frames stay on the GPU and are copied into the
    // texture there (video_d3d12.hpp), and 8-bit video is NV12, two planes
    // as the decoder has them, rather than IYUV.
#if defined(_WIN32)
    VideoD3D12 d3d12_;
#endif
    bool gpu_frames_ = false;
    bool use_nv12_ = false;

    // Presentation clocks
    double playback_clock_ = 0.0;
    double last_frame_pts_ = -1.0;

    bool step_frames_ = false;
    double step_pts_ = -1.0;

    void decode_loop();
    void clear_queue();

#if defined(__linux__)
    // NV12 and P010 frames are uploaded through a transfer buffer kept for
    // the video's life, into the GPU textures behind texture_, rather than
    // SDL_UpdateNVTexture, which makes and frees a buffer the size of the
    // frame every time: 3.7 ms of the main thread for each 1080p frame,
    // against well under one this way. False when it can't (not SDL's GPU
    // renderer), and the frame goes the usual way.
    bool upload_planes(SDL_Renderer* renderer, const AVFrame* frame);
    void release_upload_buffer();
    SDL_GPUDevice* upload_gpu_ = nullptr;
    SDL_GPUTransferBuffer* upload_buf_ = nullptr;
    Uint32 upload_size_ = 0;
#endif
};
