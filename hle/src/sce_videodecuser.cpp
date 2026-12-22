#include "vitahle/hle_runtime.hpp"
#include "gxm_gpu.hpp"

#include <cstdlib>
#include <iostream>
#include <unordered_map>
#include <unordered_set>
#if defined(_WIN32) && defined(VITAHLE_HAS_FFMPEG)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <d3d11.h>
#endif
#include <vector>

#ifdef VITAHLE_HAS_FFMPEG
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#ifdef _WIN32
#include <libavutil/hwcontext_d3d11va.h>
#endif
#include <libswscale/swscale.h>
}
#endif

namespace vitahle {

#ifdef VITAHLE_HAS_FFMPEG
namespace {
// Reuse one hardware device for the logos and opening. FFmpeg negotiates a
// software pixel format if the adapter cannot decode the input profile.
struct VideoDevice {
    AVBufferRef *device = nullptr;
    bool attempted = false;
    unsigned hardware = 0, software = 0, direct = 0;
    std::shared_ptr<gxm::SharedGpu> shared;
    bool shared_device = false;
#ifdef _WIN32
    static AVPixelFormat choose(AVCodecContext *ctx, const AVPixelFormat *formats) {
        for (auto p = formats; *p != AV_PIX_FMT_NONE; ++p) {
            if (*p != AV_PIX_FMT_D3D11) continue;
            AVBufferRef *pool = nullptr;
            if (avcodec_get_hw_frames_parameters(ctx, ctx->hw_device_ctx, *p, &pool) == 0) {
                auto *frames = reinterpret_cast<AVHWFramesContext *>(pool->data);
                auto *d3d = static_cast<AVD3D11VAFramesContext *>(frames->hwctx);
                d3d->BindFlags |= D3D11_BIND_SHADER_RESOURCE;
                // The guest holds queued pictures until their next buffer reuse.
                frames->initial_pool_size += 12;
                if (av_hwframe_ctx_init(pool) == 0) {
                    av_buffer_unref(&ctx->hw_frames_ctx);
                    ctx->hw_frames_ctx = pool;
                } else av_buffer_unref(&pool);
            }
            return *p;
        }
        return avcodec_default_get_format(ctx, formats);
    }
#endif

    void attach(AVCodecContext *ctx) {
#ifdef _WIN32
        if (!attempted) {
            attempted = true;
            auto *flag = std::getenv("DIABOLIK_GPU_VIDEO");
            if (!flag) flag = std::getenv("DIABOLIK_GPU_GXM");
            if (flag && (!*flag || *flag == '0')) return;
            for (int i=0; const auto *cfg = avcodec_get_hw_config(ctx->codec, i); ++i) {
                if (cfg->pix_fmt != AV_PIX_FMT_D3D11 ||
                    !(cfg->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX)) continue;
                const auto *mode = std::getenv("DIABOLIK_ZERO_COPY");
                if ((!mode || *mode != '0') && shared && shared->gpu) {
                    auto *native = static_cast<ID3D11Device *>(shared->gpu->decoder_device());
                    if (native && (device = av_hwdevice_ctx_alloc(cfg->device_type))) {
                        auto *hw = reinterpret_cast<AVHWDeviceContext *>(device->data);
                        native->AddRef();
                        static_cast<AVD3D11VADeviceContext *>(hw->hwctx)->device = native;
                        if (av_hwdevice_ctx_init(device) == 0) shared_device = true;
                        else av_buffer_unref(&device);
                    }
                }
                if (!device && av_hwdevice_ctx_create(&device, cfg->device_type, nullptr, nullptr, 0) < 0)
                    std::cerr << "[GPU video] D3D11VA unavailable, using software\n";
                break;
            }
        }
        if (device) ctx->hw_device_ctx = av_buffer_ref(device);
        if (shared_device && ctx->hw_device_ctx) ctx->get_format = choose;
#else
        (void)ctx;
#endif
    }

    ~VideoDevice() {
        if ((hardware || software) && std::getenv("DIABOLIK_GXM_STATS"))
            std::cerr << "[GPU video] D3D11VA=" << hardware << " direct=" << direct << " software=" << software << '\n';
        av_buffer_unref(&device);
    }
};

struct Decoder {
    std::shared_ptr<VideoDevice> video;
    AVFrame *download = nullptr;
    std::vector<std::uint8_t> pixels;
    AVCodecContext *codec = avcodec_alloc_context3(avcodec_find_decoder(AV_CODEC_ID_H264));
    AVFrame *frame = av_frame_alloc();
    SwsContext *scaler = nullptr;
    bool draining = false;
    std::unordered_set<unsigned> held;
    void release_pictures() {
        for (auto base : held) video->shared->gpu->forget_video(base);
        held.clear();
    }
    ~Decoder() {
        release_pictures();
        sws_freeContext(scaler);
        av_frame_free(&download);
        av_frame_free(&frame);
        avcodec_free_context(&codec);
    }

    bool output(vitarecomp::GuestMemory &mem, std::uint32_t list) {
        if (!mem.read32(list + 4u)) return false;
        const auto entries = mem.read32(list + 8u);
        if (!entries || !mem.is_mapped(entries, 4u)) return false;
        const auto picture = mem.read32(entries);
        if (!picture || !mem.is_mapped(picture, 100u)) return false;
        const auto format = mem.read32(picture + 4u);
        if (std::getenv("DIABOLIK_MOVIE_TRACE")) {
            static unsigned reports = 0;
            if (reports++ < 4)
                std::cerr << "[HOST AVC FRAME] fmt=" << format << " pitch=" << mem.read32(picture + 8)
                          << " size=" << frame->width << 'x' << frame->height << '\n';
        }
        if (format != 0u && format != 0x20u) return false;
        const bool yuv = format == 0x20u;
        const auto width = frame->width, height = frame->height;
        if (width <= 0 || height <= 0 || width > 4096 || height > 4096) return false;
        const auto pitch = mem.read32(picture + 8u);
        if (pitch > 4096) return false;
        const auto stride = (pitch ? pitch : static_cast<unsigned>(width)) * (yuv ? 1u : 4u);
        const auto base = mem.read32(picture + 60u);
        const auto explicit_uv = mem.read32(picture + 64u);
        const auto plane = stride * height;
        const auto uv = explicit_uv ? explicit_uv : base + plane;
        if (stride < unsigned(width) * (yuv ? 1u : 4u) ||
            !base || !mem.is_mapped(base, stride * height) ||
            (yuv && ((!explicit_uv && uv < base) ||
                      !mem.is_mapped(uv, stride * ((height + 1) / 2))))) return false;
        const bool planar = yuv && !explicit_uv && !((width | height | stride) & 1u);
        if (held.erase(base)) video->shared->gpu->forget_video(base);
        if (video->shared_device && planar && frame->format == AV_PIX_FMT_D3D11 &&
            width == 960 && height == 544 && stride == 960) {
            auto keep = std::shared_ptr<AVFrame>(av_frame_clone(frame), [](AVFrame *p) { av_frame_free(&p); });
            if (video->shared->gpu->video(base, frame->data[0], static_cast<unsigned>(
                    reinterpret_cast<std::uintptr_t>(frame->data[1])), std::move(keep))) {
                held.insert(base);
                ++video->hardware;
                ++video->direct;
                return complete(mem, picture, list);
            }
        }
        const AVFrame *input = frame;
        if (frame->format == AV_PIX_FMT_D3D11) {
            if (!download) download = av_frame_alloc();
            if (!download) return false;
            if (download->width != width || download->height != height) av_frame_unref(download);
            if (av_hwframe_transfer_data(download, frame, 0) < 0) return false;
            input = download;
            ++video->hardware;
        } else {
            ++video->software;
        }
        // The single-buffer 0x20 path feeds GXM 0x90003000 (Y, V, U). Its
        // half-pitch V and U planes are separate even for an NV12 decoder.
        // Retain the separate UV buffer layout for two-pointer requests.
        if (yuv && !planar && input->format == AV_PIX_FMT_NV12 && !(width & 1)) {
            // The guest consumes these planes before submitting its YUV texture.
            // Copy only visible bytes when a D3D staging row has extra padding.
            for (int i=0; i<2; ++i) {
                const auto dst = i ? uv : base;
                const auto rows = i ? (height+1)/2 : height;
                const auto *src = input->data[i];
                const auto step = input->linesize[i];
                if (step == width && stride == unsigned(width))
                    mem.write_bytes(dst, {src, stride * rows});
                else for (int y=0; y<rows; ++y)
                    mem.write_bytes(dst + y*stride, {src + y*step, unsigned(width)});
            }
        } else {
            const auto output_format = planar ? AV_PIX_FMT_YUV420P : yuv ? AV_PIX_FMT_NV12 : AV_PIX_FMT_RGBA;
            scaler = sws_getCachedContext(scaler, width, height, static_cast<AVPixelFormat>(input->format),
                                          width, height, output_format,
                                          SWS_BILINEAR, nullptr, nullptr, nullptr);
            if (!scaler) return false;
            pixels.resize(plane + (yuv ? stride * ((height + 1) / 2) : 0u) + 64u);
            const int chroma_pitch = static_cast<int>(planar ? stride / 2 : stride);
            std::uint8_t *data[4]{pixels.data(), yuv ? pixels.data() + plane + (planar ? plane / 4 : 0u) : nullptr,
                                  planar ? pixels.data() + plane : nullptr, nullptr};
            const int lines[4]{static_cast<int>(stride), yuv ? chroma_pitch : 0,
                               planar ? chroma_pitch : 0, 0};
            if (sws_scale(scaler, input->data, input->linesize, 0, height, data, lines) != height) return false;
            mem.write_bytes(base, std::span(pixels).first(plane));
            if (yuv) mem.write_bytes(uv, std::span(pixels).subspan(plane, stride * ((height + 1) / 2)));
        }
        return complete(mem, picture, list);
    }
    bool complete(vitarecomp::GuestMemory &mem, unsigned picture, unsigned list) {
        mem.write32(picture + 20u, frame->width);
        mem.write32(picture + 24u, frame->height);
        if (frame->pts != AV_NOPTS_VALUE) {
            mem.write32(picture + 92u, static_cast<std::uint64_t>(frame->pts) >> 32u);
            mem.write32(picture + 96u, static_cast<std::uint32_t>(frame->pts));
        }
        mem.write32(list, 1);
        return true;
    }
};
}
#endif

void register_sce_videodecuser(vitarecomp::Runtime &runtime, std::shared_ptr<gxm::SharedGpu> shared) {
#ifdef VITAHLE_HAS_FFMPEG
    constexpr std::uint32_t error = 0xFFFFFFFFu;
    auto decoders = std::make_shared<std::unordered_map<std::uint32_t, std::unique_ptr<Decoder>>>();
    auto video = std::make_shared<VideoDevice>();
    video->shared = std::move(shared);
    runtime.register_hle("SceVideodecUser", 0xE82BB69Bu, [decoders, video](auto &, auto &ctx) {
        const auto control = ctx.gpr[1];
        auto decoder = std::make_unique<Decoder>();
        if (!control || !decoder->codec || !decoder->codec->codec || !decoder->frame) {
            ctx.gpr[0] = error;
            return;
        }
        decoder->video = video;
        video->attach(decoder->codec);
        if (avcodec_open2(decoder->codec, decoder->codec->codec, nullptr) < 0) {
            ctx.gpr[0] = error;
            return;
        }
        decoders->insert_or_assign(control, std::move(decoder));
        ctx.gpr[0] = 0;
    });
    runtime.register_hle("SceVideodecUser", 0x8A0E359Eu, [decoders](auto &, auto &ctx) {
        decoders->erase(ctx.gpr[0]);
        ctx.gpr[0] = 0;
    });
    runtime.register_hle("SceVideodecUser", 0x25F31020u, [decoders](auto &, auto &ctx) {
        if (const auto it = decoders->find(ctx.gpr[0]); it != decoders->end()) {
            it->second->release_pictures();
            avcodec_flush_buffers(it->second->codec);
            it->second->draining = false;
        }
        ctx.gpr[0] = 0;
    });
    auto decode = [decoders](bool stop, auto &rt, auto &ctx) {
        auto &mem = rt.memory();
        const auto list = ctx.gpr[stop ? 1 : 2];
        const auto it = decoders->find(ctx.gpr[0]);
        ctx.gpr[0] = error;
        if (!list || !mem.is_mapped(list, 12u) || it == decoders->end()) {
            static unsigned failures = 0;
            if (std::getenv("DIABOLIK_MOVIE_TRACE") && failures++ < 4)
                std::cerr << "[HOST AVC] missing decoder or picture list\n";
            return;
        }
        mem.write32(list, 0);
        auto &dec = *it->second;
        if (stop) {
            if (!dec.draining) {
                const int sent = avcodec_send_packet(dec.codec, nullptr);
                if (sent < 0 && sent != AVERROR(EAGAIN) && sent != AVERROR_EOF) return;
                dec.draining = sent != AVERROR(EAGAIN);
            }
        } else {
            const auto au = ctx.gpr[1];
            if (!au || !mem.is_mapped(au, 24u)) return;
            const auto data = mem.read32(au + 16u), size = mem.read32(au + 20u);
            if (!size || size > 0x00400000u || !mem.is_mapped(data, size)) {
                static unsigned failures = 0;
                if (std::getenv("DIABOLIK_MOVIE_TRACE") && failures++ < 4)
                    std::cerr << "[HOST AVC] invalid access unit size=" << size << '\n';
                return;
            }
            auto *packet = av_packet_alloc();
            if (!packet) return;
            int sent = av_new_packet(packet, static_cast<int>(size));
            if (sent >= 0) {
                mem.read_bytes(data, std::span(packet->data, size));
                packet->pts = static_cast<std::int64_t>((std::uint64_t{mem.read32(au)} << 32u) | mem.read32(au + 4u));
                sent = avcodec_send_packet(dec.codec, packet);
                if (sent == AVERROR(EAGAIN) && avcodec_receive_frame(dec.codec, dec.frame) == 0) {
                    const bool wrote = dec.output(mem, list);
                    av_frame_unref(dec.frame);
                    sent = avcodec_send_packet(dec.codec, packet);
                    av_packet_free(&packet);
                    ctx.gpr[0] = sent >= 0 && wrote ? 0u : error;
                    return;
                }
            }
            av_packet_free(&packet);
            if (sent < 0) return;
        }
        const int received = avcodec_receive_frame(dec.codec, dec.frame);
        if (received == 0) {
            const bool wrote = dec.output(mem, list);
            av_frame_unref(dec.frame);
            if (!wrote) return;
        } else if (received != AVERROR(EAGAIN) && received != AVERROR_EOF) return;
        ctx.gpr[0] = 0;
    };
    runtime.register_hle("SceVideodecUser", 0xD6190A06u, [decode](auto &rt, auto &ctx) { decode(false, rt, ctx); });
    runtime.register_hle("SceVideodecUser", 0x9648D853u, [decode](auto &rt, auto &ctx) { decode(true, rt, ctx); });
#else
    auto empty = [](unsigned reg, auto &rt, auto &ctx) {
        if (ctx.gpr[reg] && rt.memory().is_mapped(ctx.gpr[reg], 4u)) rt.memory().write32(ctx.gpr[reg], 0u);
        ctx.gpr[0] = 0;
    };
    runtime.register_hle("SceVideodecUser", 0xD6190A06u, [empty](auto &rt, auto &ctx) { empty(2, rt, ctx); });
    runtime.register_hle("SceVideodecUser", 0x9648D853u, [empty](auto &rt, auto &ctx) { empty(1, rt, ctx); });
    for (auto nid : {0xE82BB69Bu, 0x8A0E359Eu, 0x25F31020u})
        runtime.register_hle("SceVideodecUser", nid, [](auto &, auto &ctx) { ctx.gpr[0] = 0; });
#endif
    runtime.register_hle("SceVideodecUser", 0x3A5F4924u, [](auto &, auto &ctx) { ctx.gpr[0] = 0; });
    runtime.register_hle("SceVideodecUser", 0x441673E3u, [](auto &, auto &ctx) { ctx.gpr[0] = 0x00400000u; });
    runtime.register_hle("SceVideodecUser", 0x97E95EDBu, [](auto &rt, auto &ctx) {
        if (ctx.gpr[2] && rt.memory().is_mapped(ctx.gpr[2], 4u)) rt.memory().write32(ctx.gpr[2], 4096);
        ctx.gpr[0] = 0;
    });
    runtime.register_hle("SceVideodecUser", 0xF1AF65A3u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) { ctx.gpr[0] = 0u; }); // sceVideodecInitLibrary
}

} // namespace vitahle
