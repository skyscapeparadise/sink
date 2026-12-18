#include "video_engine.hpp"
#include <iostream>
#include <chrono>
#include <cstring>

extern "C" {
#include <libavutil/imgutils.h>
}

// The platform's hardware decoder for frames that go through the CPU:
// VideoToolbox on macOS, D3D11VA on Windows, VAAPI on Linux, returned by
// av_hwframe_transfer_data. On Windows, D3D12VA (video_d3d12.hpp) comes first
// and keeps frames on the GPU; D3D11VA is what's left when it can't.
#if defined(_WIN32)
static constexpr AVHWDeviceType kHwDevice = AV_HWDEVICE_TYPE_D3D11VA;
static constexpr AVPixelFormat kHwPixelFormat = AV_PIX_FMT_D3D11;
static constexpr const char* kHwName = "D3D11VA";
#elif defined(__linux__)
static constexpr AVHWDeviceType kHwDevice = AV_HWDEVICE_TYPE_VAAPI;
static constexpr AVPixelFormat kHwPixelFormat = AV_PIX_FMT_VAAPI;
static constexpr const char* kHwName = "VAAPI";
#else
static constexpr AVHWDeviceType kHwDevice = AV_HWDEVICE_TYPE_VIDEOTOOLBOX;
static constexpr AVPixelFormat kHwPixelFormat = AV_PIX_FMT_VIDEOTOOLBOX;
static constexpr const char* kHwName = "VideoToolbox";
#endif

// Codecs the hardware decoder takes (vendor/build_ffmpeg*.sh enables exactly
// these hwaccels). Windows and Linux (VAAPI) have no ProRes decoder in
// hardware, but do have VP9 and AV1 on any recent GPU.
static bool hw_decodes(AVCodecID id) {
#if defined(_WIN32) || defined(__linux__)
    return id == AV_CODEC_ID_H264 || id == AV_CODEC_ID_HEVC || id == AV_CODEC_ID_VP9 || id == AV_CODEC_ID_AV1;
#else
    return id == AV_CODEC_ID_H264 || id == AV_CODEC_ID_HEVC || id == AV_CODEC_ID_PRORES;
#endif
}

// Callback invoked by the FFmpeg codec context to select the hardware pixel format
static enum AVPixelFormat get_hw_format(AVCodecContext* ctx, const enum AVPixelFormat* pix_fmts) {
    for (const enum AVPixelFormat* p = pix_fmts; *p != AV_PIX_FMT_NONE; p++) {
        if (*p == kHwPixelFormat) {
            return *p;
        }
    }
    // Fall back to standard software format if the hardware one is not in the list
    return pix_fmts[0];
}

#if defined(_WIN32)
// The same, for D3D12VA (frames on the renderer's device: video_d3d12.hpp).
static enum AVPixelFormat get_d3d12_format(AVCodecContext*, const enum AVPixelFormat* pix_fmts) {
    for (const enum AVPixelFormat* p = pix_fmts; *p != AV_PIX_FMT_NONE; p++) {
        if (*p == AV_PIX_FMT_D3D12) return *p;
    }
    return pix_fmts[0];
}

// Whether this FFmpeg can decode `codec` with D3D12VA. Without it the codec
// would fall to software, so D3D11VA is used instead.
static bool d3d12_decodes(const AVCodec* codec) {
    for (int i = 0;; ++i) {
        const AVCodecHWConfig* config = avcodec_get_hw_config(codec, i);
        if (!config) return false;
        if (config->device_type == AV_HWDEVICE_TYPE_D3D12VA &&
            (config->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX)) {
            return true;
        }
    }
}
#endif

VideoEngine::VideoEngine() {}

VideoEngine::~VideoEngine() {
    close_video();
}

bool VideoEngine::open_video(SDL_Renderer* renderer, const std::string& filepath) {
    filepath_ = filepath;

    if (avformat_open_input(&format_ctx_, filepath.c_str(), nullptr, nullptr) < 0) {
        std::cerr << "Failed to open video file: " << filepath << std::endl;
        return false;
    }

    if (avformat_find_stream_info(format_ctx_, nullptr) < 0) {
        std::cerr << "Failed to find stream info for video: " << filepath << std::endl;
        close_video();
        return false;
    }

    // Find the primary video stream
    for (unsigned int i = 0; i < format_ctx_->nb_streams; i++) {
        if (format_ctx_->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
            video_stream_index_ = i;
            break;
        }
    }

    if (video_stream_index_ == -1) {
        std::cerr << "No video stream found in file: " << filepath << std::endl;
        close_video();
        return false;
    }

    AVCodecParameters* codec_params = format_ctx_->streams[video_stream_index_]->codecpar;
    const AVCodec* codec = avcodec_find_decoder(codec_params->codec_id);
    if (!codec) {
        std::cerr << "Suitable decoder not found for video codec." << std::endl;
        close_video();
        return false;
    }

    codec_ctx_ = avcodec_alloc_context3(codec);
    if (!codec_ctx_) {
        std::cerr << "Failed to allocate codec context." << std::endl;
        close_video();
        return false;
    }

    if (avcodec_parameters_to_context(codec_ctx_, codec_params) < 0) {
        std::cerr << "Failed to copy codec parameters to context." << std::endl;
        close_video();
        return false;
    }

    // Only attempt hardware acceleration if dimensions are aligned to standard 8-pixel macroblock boundaries.
    // This avoids VideoToolbox failures on custom dimensions (e.g. 2400x1676).
    bool dims_aligned = (codec_params->width % 8 == 0) && (codec_params->height % 8 == 0);
    bool is_hw_supported_codec = hw_decodes(codec_params->codec_id);

    gpu_frames_ = false;
    use_nv12_ = false;
    max_queue_size_ = 10;
#if defined(_WIN32)
    // Decoded on the renderer's own device, and copied to the texture there.
    if (dims_aligned && is_hw_supported_codec && d3d12_decodes(codec) &&
        d3d12_.init(renderer)) {
        if (AVBufferRef* device = d3d12_.make_hw_device()) {
            codec_ctx_->hw_device_ctx = device;
            codec_ctx_->get_format = get_d3d12_format;
            // Frames are held in the queue and while being copied, out of
            // the decoder's pool; at 4K each is 12 to 25 MB of video memory.
            max_queue_size_ = 4;
            codec_ctx_->extra_hw_frames = static_cast<int>(max_queue_size_) + 4;
            gpu_frames_ = true;
            std::cout << "Video Background: D3D12VA decoding, frames kept on the GPU." << std::endl;
        } else {
            d3d12_.cleanup();
        }
    }
    if (gpu_frames_) {
    } else
#endif
    if (dims_aligned && is_hw_supported_codec) {
        AVBufferRef* hw_device_ctx = nullptr;
        int hw_ret = av_hwdevice_ctx_create(&hw_device_ctx, kHwDevice, nullptr, nullptr, 0);
        if (hw_ret >= 0) {
            codec_ctx_->hw_device_ctx = av_buffer_ref(hw_device_ctx);
            codec_ctx_->get_format = get_hw_format;
            av_buffer_unref(&hw_device_ctx);
            std::cout << "Video Background: " << kHwName << " hardware accelerated decoding enabled." << std::endl;
        } else {
            std::cout << "Video Background: " << kHwName << " hardware device context creation failed. Using software decoding." << std::endl;
        }
    } else {
        std::cout << "Video Background: Non-standard dimensions or unsupported codec for hardware. Using software decoding." << std::endl;
    }

    if (avcodec_open2(codec_ctx_, codec, nullptr) < 0) {
        std::cerr << "Failed to open video codec." << std::endl;
        close_video();
        return false;
    }

    width_ = codec_ctx_->width;
    height_ = codec_ctx_->height;
    
    AVRational tb = format_ctx_->streams[video_stream_index_]->time_base;
    time_base_ = av_q2d(tb);

    // Detect HDR metadata:
    if (codec_ctx_->color_trc == AVCOL_TRC_SMPTE2084 || 
        codec_ctx_->color_trc == AVCOL_TRC_ARIB_STD_B67 ||
        codec_ctx_->color_primaries == AVCOL_PRI_BT2020) {
        is_hdr_ = true;
        std::cout << "Video Background: HDR metadata detected (BT.2020 / PQ / HLG)" << std::endl;
    } else {
        is_hdr_ = false;
        std::cout << "Video Background: SDR content detected (sRGB / BT.709)" << std::endl;
    }

    // Map FFmpeg video colorspace parameters to the correct SDL3 YUV colorspace
    SDL_Colorspace sdl_colorspace = SDL_COLORSPACE_BT709_LIMITED; // standard HD default
    
    if (codec_ctx_->colorspace == AVCOL_SPC_BT2020_NCL || 
        codec_ctx_->colorspace == AVCOL_SPC_BT2020_CL) {
        if (codec_ctx_->color_trc == AVCOL_TRC_ARIB_STD_B67) {
            // Construct a custom HLG colorspace using SDL3's bitfield definition macro
            sdl_colorspace = static_cast<SDL_Colorspace>(
                SDL_DEFINE_COLORSPACE(
                    SDL_COLOR_TYPE_YCBCR,
                    (codec_ctx_->color_range == AVCOL_RANGE_JPEG ? SDL_COLOR_RANGE_FULL : SDL_COLOR_RANGE_LIMITED),
                    SDL_COLOR_PRIMARIES_BT2020,
                    SDL_TRANSFER_CHARACTERISTICS_HLG,
                    SDL_MATRIX_COEFFICIENTS_BT2020_NCL,
                    SDL_CHROMA_LOCATION_LEFT
                )
            );
            std::cout << "Video Background: Custom HLG colorspace mapped successfully." << std::endl;
            is_hlg_ = true;
        } else {
            if (codec_ctx_->color_range == AVCOL_RANGE_JPEG) {
                sdl_colorspace = SDL_COLORSPACE_BT2020_FULL;
            } else {
                sdl_colorspace = SDL_COLORSPACE_BT2020_LIMITED;
            }
        }
    } else if (codec_ctx_->colorspace == AVCOL_SPC_BT470BG || 
               codec_ctx_->colorspace == AVCOL_SPC_SMPTE170M || 
               codec_ctx_->colorspace == AVCOL_SPC_SMPTE240M) {
        if (codec_ctx_->color_range == AVCOL_RANGE_JPEG) {
            sdl_colorspace = SDL_COLORSPACE_BT601_FULL;
        } else {
            sdl_colorspace = SDL_COLORSPACE_BT601_LIMITED;
        }
    } else {
        if (codec_ctx_->color_range == AVCOL_RANGE_JPEG) {
            sdl_colorspace = SDL_COLORSPACE_BT709_FULL;
        } else {
            sdl_colorspace = SDL_COLORSPACE_BT709_LIMITED;
        }
    }

    // Pick the texture format from the source bit depth. VideoToolbox returns
    // P010 for 10-bit HEVC and the software decoders produce yuv420p10; forcing
    // either into 8-bit YUV420P discards exactly the precision HDR needs. P010
    // carries the full 10 bits through to the GPU, and it also removes the
    // per-frame swscale pass on the hardware path, since VideoToolbox is
    // already handing back the format the texture wants.
    AVPixelFormat src_pix = (codec_ctx_->pix_fmt != AV_PIX_FMT_NONE)
                              ? codec_ctx_->pix_fmt
                              : static_cast<AVPixelFormat>(codec_params->format);
    const AVPixFmtDescriptor* pix_desc = av_pix_fmt_desc_get(src_pix);
    use_p010_ = (pix_desc != nullptr && pix_desc->comp[0].depth > 8);
    use_nv12_ = gpu_frames_ && !use_p010_;
#if defined(__linux__)
    // VAAPI hands 8-bit frames back as NV12, which the texture can take as
    // they are; converting each to IYUV on the CPU was most of what playing
    // the video cost. (Software decoding, if it comes to that, converts.)
    if (codec_ctx_->hw_device_ctx && !use_p010_) use_nv12_ = true;
#endif

    // Create SDL streaming texture using SDL Properties API to support color management
    SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_ACCESS_NUMBER, SDL_TEXTUREACCESS_STREAMING);
    SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_WIDTH_NUMBER, width_);
    SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_HEIGHT_NUMBER, height_);
    SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_FORMAT_NUMBER,
                          use_p010_ ? SDL_PIXELFORMAT_P010 : use_nv12_ ? SDL_PIXELFORMAT_NV12 : SDL_PIXELFORMAT_IYUV);
    SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_COLORSPACE_NUMBER, sdl_colorspace);
    
    if (is_hdr_) {
        // Calibrate diffuse white point to 250.0f to deepen shadow curves and contrast
        SDL_SetFloatProperty(props, SDL_PROP_TEXTURE_CREATE_SDR_WHITE_POINT_FLOAT, 250.0f);
        // HLG's peak over its reference white, which hlg_video.cpp's shader
        // works to; PQ keeps the 4x it was tuned with.
        SDL_SetFloatProperty(props, SDL_PROP_TEXTURE_CREATE_HDR_HEADROOM_FLOAT,
                             is_hlg_ && use_p010_ ? HlgVideo::kHeadroom : 4.0f);
    }
    
    texture_ = SDL_CreateTextureWithProperties(renderer, props);
    SDL_DestroyProperties(props);

    // Not every renderer backend accepts P010. Fall back to 8-bit rather than
    // losing the background entirely -- the result is what shipped before this
    // change, so the fallback is no worse than the old behaviour.
    if (!texture_ && (use_p010_ || use_nv12_)) {
        std::cerr << "Video Background: P010 texture unsupported (" << SDL_GetError()
                  << "), falling back to 8-bit YUV" << std::endl;
        use_p010_ = false;
        use_nv12_ = false;
        gpu_frames_ = false;  // the copy needs the decoder's two planes; frames go through the CPU
        props = SDL_CreateProperties();
        SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_ACCESS_NUMBER, SDL_TEXTUREACCESS_STREAMING);
        SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_WIDTH_NUMBER, width_);
        SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_HEIGHT_NUMBER, height_);
        SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_FORMAT_NUMBER, SDL_PIXELFORMAT_IYUV);
        SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_COLORSPACE_NUMBER, sdl_colorspace);
        if (is_hdr_) {
            SDL_SetFloatProperty(props, SDL_PROP_TEXTURE_CREATE_SDR_WHITE_POINT_FLOAT, 250.0f);
            SDL_SetFloatProperty(props, SDL_PROP_TEXTURE_CREATE_HDR_HEADROOM_FLOAT, 4.0f);
        }
        texture_ = SDL_CreateTextureWithProperties(renderer, props);
        SDL_DestroyProperties(props);
    }
    if (texture_ && is_hlg_ && use_p010_) {
        hlg_active_ = hlg_.init(renderer, texture_, codec_ctx_->color_range == AVCOL_RANGE_JPEG);
    }
    if (texture_) {
        std::cout << "Video Background: texture format "
                  << (use_p010_ ? "P010 (10-bit)" : use_nv12_ ? "NV12 (8-bit)" : "IYUV (8-bit)") << std::endl;
    }

    if (!texture_) {
        std::cerr << "Failed to create video background texture: " << SDL_GetError() << std::endl;
        close_video();
        return false;
    }

    std::cout << "Successfully opened video: " << filepath_ << " (" << width_ << "x" << height_ << ")" << std::endl;
    first_frame_rendered_ = false;
    return true;
}

void VideoEngine::close_video() {
    stop();
#if defined(_WIN32)
    d3d12_.cleanup();  // copies in flight finish before the texture goes
#elif defined(__linux__)
    release_upload_buffer();
#endif
    first_frame_rendered_ = false;
    hlg_.cleanup();
    hlg_active_ = false;
    is_hlg_ = false;
    if (texture_) {
        SDL_DestroyTexture(texture_);
        texture_ = nullptr;
    }
    if (codec_ctx_) {
        avcodec_free_context(&codec_ctx_);
        codec_ctx_ = nullptr;
    }
    if (format_ctx_) {
        avformat_close_input(&format_ctx_);
        format_ctx_ = nullptr;
    }
    video_stream_index_ = -1;
    width_ = 0;
    height_ = 0;
    is_hdr_ = false;
}

void VideoEngine::start() {
    if (running_) return;
    // decode_loop() can clear running_ on its own (the software-decoder
    // fallback path below), which leaves the thread finished but still
    // joinable. Move-assigning onto a joinable std::thread calls
    // std::terminate(), so reap any such leftover before starting a new one.
    if (decode_thread_.joinable()) {
        decode_thread_.join();
    }
    running_ = true;
    eof_ = false;
    playback_clock_ = 0.0;
    last_frame_pts_ = -1.0;
    decode_thread_ = std::thread(&VideoEngine::decode_loop, this);
}

void VideoEngine::stop() {
    // Not gated on running_: decode_loop() can clear it itself (see the
    // software-decoder fallback), and an early return here would skip the
    // join and leak a joinable thread into the next start().
    running_ = false;
    if (decode_thread_.joinable()) {
        decode_thread_.join();
    }
    clear_queue();
}

void VideoEngine::update_frame(SDL_Renderer* renderer, float dt) {
    if (!running_) return;

    // Advance our playback clock based on frame delta time (capped at 0.1 seconds to prevent spikes)
    playback_clock_ += std::min(0.1, static_cast<double>(dt));
    double elapsed_sec = playback_clock_;

    AVFrame* frame_to_upload = nullptr;

    if (step_frames_) {
        // The next frame, waiting up to two seconds for the decoder.
        step_pts_ = -1.0;
        for (int waited = 0; !frame_to_upload && waited < 2000; ++waited) {
            {
                std::lock_guard<std::mutex> lock(queue_mutex_);
                if (!frame_queue_.empty()) {
                    frame_to_upload = frame_queue_.front();
                    frame_queue_.pop();
                }
            }
            if (!frame_to_upload) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (frame_to_upload) step_pts_ = frame_to_upload->pts * time_base_;
    } else {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        
        while (!frame_queue_.empty()) {
            AVFrame* frame = frame_queue_.front();
            double frame_time = frame->pts * time_base_;

            // If the frame's PTS is due (or past due), mark it for display
            if (elapsed_sec >= frame_time) {
                if (frame_to_upload) {
                    av_frame_free(&frame_to_upload); // Drop late frame
                }
                frame_to_upload = frame;
                frame_queue_.pop();
                
                // If PTS jumps backward (e.g. video looped), adjust our playback clock
                if (frame_time < last_frame_pts_) {
                    playback_clock_ = frame_time;
                    elapsed_sec = frame_time;
                }
                last_frame_pts_ = frame_time;
            } else {
                // Next frame is in the future
                break;
            }
        }
    }

#if defined(_WIN32)
    // A frame still on the GPU: copied there, and held until it has been.
    if (frame_to_upload && frame_to_upload->format == AV_PIX_FMT_D3D12) {
        if (d3d12_.copy(frame_to_upload, texture_, width_, height_)) {
            first_frame_rendered_ = true;
        } else {
            av_frame_free(&frame_to_upload);
        }
        return;
    }
#endif
    if (frame_to_upload) {
        // Upload planes directly to the texture (GPU handles YUV -> RGB).
        // P010 and NV12 are semi-planar: Y plus a single interleaved UV plane.
        if ((use_p010_ || use_nv12_)
#if defined(__linux__)
            && !upload_planes(renderer, frame_to_upload)
#endif
        ) {
            SDL_UpdateNVTexture(
                texture_,
                nullptr,
                frame_to_upload->data[0], frame_to_upload->linesize[0],
                frame_to_upload->data[1], frame_to_upload->linesize[1]
            );
        } else {
            SDL_UpdateYUVTexture(
                texture_,
                nullptr,
                frame_to_upload->data[0], frame_to_upload->linesize[0],
                frame_to_upload->data[1], frame_to_upload->linesize[1],
                frame_to_upload->data[2], frame_to_upload->linesize[2]
            );
        }
        av_frame_free(&frame_to_upload);
        first_frame_rendered_ = true;
    }
}

#if defined(__linux__)
void VideoEngine::release_upload_buffer() {
    if (upload_buf_ && upload_gpu_) SDL_ReleaseGPUTransferBuffer(upload_gpu_, upload_buf_);
    upload_buf_ = nullptr;
    upload_gpu_ = nullptr;
    upload_size_ = 0;
}

bool VideoEngine::upload_planes(SDL_Renderer* renderer, const AVFrame* frame) {
    SDL_GPUDevice* gpu = SDL_GetGPURendererDevice(renderer);
    const SDL_PropertiesID props = SDL_GetTextureProperties(texture_);
    auto* y_tex = static_cast<SDL_GPUTexture*>(SDL_GetPointerProperty(props, SDL_PROP_TEXTURE_GPU_TEXTURE_POINTER, nullptr));
    auto* uv_tex = static_cast<SDL_GPUTexture*>(SDL_GetPointerProperty(props, SDL_PROP_TEXTURE_GPU_TEXTURE_UV_POINTER, nullptr));
    if (!gpu || !y_tex || !uv_tex) return false;

    // The planes as the textures have them: Y at full size, then U and V
    // interleaved at half size, one byte a sample (two for P010). The UV
    // plane starts on a 16-byte boundary, which Vulkan's copies want.
    const Uint32 bpp = use_p010_ ? 2 : 1;
    const Uint32 w = static_cast<Uint32>(width_), h = static_cast<Uint32>(height_);
    const Uint32 cw = (w + 1) / 2, ch = (h + 1) / 2;
    const Uint32 y_row = w * bpp, uv_row = cw * 2 * bpp;
    const Uint32 uv_offset = (y_row * h + 15) & ~15u;
    const Uint32 size = uv_offset + uv_row * ch;

    if (!upload_buf_ || upload_gpu_ != gpu || upload_size_ != size) {
        release_upload_buffer();
        SDL_GPUTransferBufferCreateInfo info{};
        info.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
        info.size = size;
        upload_buf_ = SDL_CreateGPUTransferBuffer(gpu, &info);
        if (!upload_buf_) return false;
        upload_gpu_ = gpu;
        upload_size_ = size;
    }

    // Cycled: if the GPU still has the last frame's copy to do, SDL hands
    // over another buffer rather than waiting.
    auto* out = static_cast<uint8_t*>(SDL_MapGPUTransferBuffer(gpu, upload_buf_, true));
    if (!out) return false;
    for (Uint32 row = 0; row < h; ++row) {
        std::memcpy(out + row * y_row, frame->data[0] + static_cast<size_t>(row) * frame->linesize[0], y_row);
    }
    for (Uint32 row = 0; row < ch; ++row) {
        std::memcpy(out + uv_offset + row * uv_row, frame->data[1] + static_cast<size_t>(row) * frame->linesize[1], uv_row);
    }
    SDL_UnmapGPUTransferBuffer(gpu, upload_buf_);

    // Its own command buffer, submitted now: before the renderer's, which
    // goes at SDL_RenderPresent and draws from these textures.
    SDL_GPUCommandBuffer* cmd = SDL_AcquireGPUCommandBuffer(gpu);
    if (!cmd) return false;
    SDL_GPUCopyPass* pass = SDL_BeginGPUCopyPass(cmd);
    SDL_GPUTextureTransferInfo src{};
    SDL_GPUTextureRegion dst{};
    src.transfer_buffer = upload_buf_;
    src.offset = 0;
    src.pixels_per_row = w;
    src.rows_per_layer = h;
    dst.texture = y_tex;
    dst.w = w;
    dst.h = h;
    dst.d = 1;
    SDL_UploadToGPUTexture(pass, &src, &dst, false);
    src.offset = uv_offset;
    src.pixels_per_row = cw;
    src.rows_per_layer = ch;
    dst.texture = uv_tex;
    dst.w = cw;
    dst.h = ch;
    SDL_UploadToGPUTexture(pass, &src, &dst, false);
    SDL_EndGPUCopyPass(pass);
    return SDL_SubmitGPUCommandBuffer(cmd);
}
#endif

void VideoEngine::clear_queue() {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    while (!frame_queue_.empty()) {
        AVFrame* frame = frame_queue_.front();
        av_frame_free(&frame);
        frame_queue_.pop();
    }
}

void VideoEngine::decode_loop() {
    AVPacket* packet = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    SwsContext* sws_ctx = nullptr;

    // Whatever the texture was created as. On the hardware path with 10-bit
    // input this matches what av_hwframe_transfer_data already produces, so
    // the swscale pass below is skipped entirely.
    const AVPixelFormat target_fmt = use_p010_ ? AV_PIX_FMT_P010 : use_nv12_ ? AV_PIX_FMT_NV12 : AV_PIX_FMT_YUV420P;

    while (running_) {
        // Cap frame queue size to prevent excessive memory usage
        bool queue_full;
        {
            std::lock_guard<std::mutex> lock(queue_mutex_);
            queue_full = frame_queue_.size() >= max_queue_size_;
        }
        if (queue_full) {
            // Lock already released above; sleep to avoid spinning
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }

        int ret = av_read_frame(format_ctx_, packet);
        // At the end of the file the decoder still holds its last frame or
        // few, which it gives up only once told the file has ended. Seeking
        // straight back to the start threw them away, so every loop skipped
        // its last frame (the pool video showed 95 of its 96).
        bool draining = false;
        if (ret < 0) {
            if (ret != AVERROR_EOF) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
                continue;
            }
            draining = true;
        }

        if (draining || packet->stream_index == video_stream_index_) {
            ret = avcodec_send_packet(codec_ctx_, draining ? nullptr : packet);
            if (ret < 0 && !draining) {
                av_packet_unref(packet);
                continue;
            }
            ret = 0;

            while (ret >= 0) {
                ret = avcodec_receive_frame(codec_ctx_, frame);
                if (draining && (ret == AVERROR_EOF || ret == AVERROR(EAGAIN))) {
                    // Drained: loop, from frame 0.
                    avformat_seek_file(format_ctx_, video_stream_index_, 0, 0, 0, AVSEEK_FLAG_ANY);
                    avcodec_flush_buffers(codec_ctx_);
                    eof_ = true;
                    break;
                }
                if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) {
                    break;
                } else if (ret < 0) {
                    if (codec_ctx_->hw_device_ctx) {
                        std::cout << "Video Background: Hardware decoding failed at runtime. Falling back to software decoding..." << std::endl;
                        
                        // Deallocate hardware context
                        avcodec_free_context(&codec_ctx_);
                        
                        // Instantiate standard software decoder context
                        AVCodecParameters* sw_params = format_ctx_->streams[video_stream_index_]->codecpar;
                        const AVCodec* sw_codec = avcodec_find_decoder(sw_params->codec_id);
                        codec_ctx_ = avcodec_alloc_context3(sw_codec);
                        avcodec_parameters_to_context(codec_ctx_, sw_params);
                        
                        if (avcodec_open2(codec_ctx_, sw_codec, nullptr) < 0) {
                            std::cerr << "Video Background: Failed to open software fallback decoder." << std::endl;
                            running_ = false;
                        } else {
                            // Restart stream playback cleanly in software mode
                            avformat_seek_file(format_ctx_, video_stream_index_, 0, 0, 0, AVSEEK_FLAG_ANY);
                            avcodec_flush_buffers(codec_ctx_);
                        }
                    }
                    break;
                }

                AVFrame* queued_frame = av_frame_alloc();

                // A frame on the GPU that stays there: queued as it is.
                if (gpu_frames_ && frame->format == AV_PIX_FMT_D3D12) {
                    av_frame_move_ref(queued_frame, frame);
                    std::lock_guard<std::mutex> lock(queue_mutex_);
                    frame_queue_.push(queued_frame);
                    continue;
                }

                // If this is a hardware-accelerated frame, copy its YUV pixels back to CPU memory
                if (frame->format == kHwPixelFormat || frame->format == AV_PIX_FMT_D3D12) {
                    AVFrame* hw_cpu_frame = av_frame_alloc();
                    
                    // Let av_hwframe_transfer_data allocate buffer matching the hardware's native format
                    int transfer_ret = av_hwframe_transfer_data(hw_cpu_frame, frame, 0);
                    if (transfer_ret >= 0) {
                        hw_cpu_frame->pts = frame->pts;
                        
                        if (hw_cpu_frame->format != target_fmt) {
                            // Convert the native hardware format (e.g. NV12, UYVY) to the texture's format
                            queued_frame->format = target_fmt;
                            queued_frame->width = width_;
                            queued_frame->height = height_;
                            av_frame_get_buffer(queued_frame, 0);

                            if (!sws_ctx) {
                                sws_ctx = sws_getContext(
                                    width_, height_, (AVPixelFormat)hw_cpu_frame->format,
                                    width_, height_, target_fmt,
                                    SWS_FAST_BILINEAR, nullptr, nullptr, nullptr
                                );
                            }

                            sws_scale(
                                sws_ctx, hw_cpu_frame->data, hw_cpu_frame->linesize, 0, height_,
                                queued_frame->data, queued_frame->linesize
                            );

                            queued_frame->pts = hw_cpu_frame->pts;
                        } else {
                            // Direct copy if it already matches
                            av_frame_move_ref(queued_frame, hw_cpu_frame);
                        }
                    } else {
                        std::cerr << "Video Background: Failed to transfer hardware frame to CPU: " << transfer_ret << std::endl;
                        av_frame_free(&hw_cpu_frame);
                        av_frame_free(&queued_frame);
                        break;
                    }
                    av_frame_free(&hw_cpu_frame);
                } else if (codec_ctx_->pix_fmt != target_fmt) {
                    // Frame format doesn't match the texture. Set up scaling converter.
                    queued_frame->format = target_fmt;
                    queued_frame->width = width_;
                    queued_frame->height = height_;
                    av_frame_get_buffer(queued_frame, 0); // Allocate ref-counted buffer

                    if (!sws_ctx) {
                        sws_ctx = sws_getContext(
                            width_, height_, codec_ctx_->pix_fmt,
                            width_, height_, target_fmt,
                            SWS_FAST_BILINEAR, nullptr, nullptr, nullptr
                        );
                    }

                    sws_scale(
                        sws_ctx, frame->data, frame->linesize, 0, height_,
                        queued_frame->data, queued_frame->linesize
                    );

                    queued_frame->pts = frame->pts;
                } else {
                    // Fast zero-copy path for standard YUV420P inputs
                    av_frame_move_ref(queued_frame, frame);
                }

                // Push onto safe queue
                {
                    std::lock_guard<std::mutex> lock(queue_mutex_);
                    frame_queue_.push(queued_frame);
                }
            }
        }
        av_packet_unref(packet);
    }

    if (sws_ctx) {
        sws_freeContext(sws_ctx);
    }
    av_frame_free(&frame);
    av_packet_free(&packet);
}
