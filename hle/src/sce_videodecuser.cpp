#include "vitahle/hle_runtime.hpp"
#include "gxm_gpu.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#if defined(_WIN32) && (defined(VITAHLE_HAS_FFMPEG) || defined(VITAHLE_HAS_WMF))
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <d3d11.h>
#endif

#if defined(VITAHLE_HAS_WMF) && defined(_WIN32)
#include <mfapi.h>
#include <mfidl.h>
#include <mferror.h>
#include <mftransform.h>
#include <wmcodecdsp.h>
#include <wrl/client.h>
#elif defined(VITAHLE_HAS_FFMPEG)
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

#if defined(VITAHLE_HAS_WMF) && defined(_WIN32)
namespace {
using Microsoft::WRL::ComPtr;

inline std::uint8_t clamp_u8(int v) noexcept {
    return static_cast<std::uint8_t>(v < 0 ? 0 : (v > 255 ? 255 : v));
}

struct WmfVideoDevice {
    std::shared_ptr<gxm::SharedGpu> shared;
    bool com_owned = false;
    bool mf_started = false;
    unsigned frames = 0, direct = 0, software = 0;

    bool ensure_started() {
        if (mf_started) return true;
        const HRESULT co_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (co_hr == S_OK || co_hr == S_FALSE) {
            com_owned = true;
        } else if (co_hr != RPC_E_CHANGED_MODE) {
            return false;
        }
        if (FAILED(MFStartup(MF_VERSION))) {
            if (com_owned) {
                CoUninitialize();
                com_owned = false;
            }
            return false;
        }
        mf_started = true;
        return true;
    }

    ~WmfVideoDevice() {
        if ((frames || software) && std::getenv("DIABOLIK_GXM_STATS"))
            std::cerr << "[GPU video] WMF=" << frames << " direct=" << direct << " software=" << software << '\n';
        if (mf_started) MFShutdown();
        if (com_owned) CoUninitialize();
    }
};

struct WmfTextureSlot {
    ComPtr<ID3D11Texture2D> texture;
    bool in_use = false;
};

struct WmfDecoder {
    std::shared_ptr<WmfVideoDevice> video;
    ComPtr<IMFTransform> mft;
    std::uint32_t width = 0, height = 0;
    std::uint32_t default_stride = 0;
    bool output_provides_samples = false;
    bool streaming_started = false;
    bool draining = false;
    std::vector<std::uint8_t> scratch;
    std::vector<std::shared_ptr<WmfTextureSlot>> texture_pool;
    std::unordered_set<std::uint32_t> held;

    void release_pictures() {
        if (video && video->shared && video->shared->gpu) {
            for (const auto base : held) video->shared->gpu->forget_video(base);
        }
        held.clear();
    }

    ~WmfDecoder() {
        release_pictures();
        mft.Reset();
    }

    bool select_nv12_output() {
        for (DWORD i = 0;; ++i) {
            ComPtr<IMFMediaType> type;
            const HRESULT hr = mft->GetOutputAvailableType(0, i, &type);
            if (FAILED(hr)) return false;
            GUID sub{};
            if (SUCCEEDED(type->GetGUID(MF_MT_SUBTYPE, &sub)) && sub == MFVideoFormat_NV12) {
                if (FAILED(mft->SetOutputType(0, type.Get(), 0))) return false;
                ComPtr<IMFMediaType> cur;
                if (SUCCEEDED(mft->GetOutputCurrentType(0, &cur))) {
                    MFGetAttributeSize(cur.Get(), MF_MT_FRAME_SIZE, &width, &height);
                    UINT32 stride_val = 0;
                    if (SUCCEEDED(cur->GetUINT32(MF_MT_DEFAULT_STRIDE, &stride_val)) &&
                        static_cast<std::int32_t>(stride_val) > 0) {
                        default_stride = stride_val;
                    } else {
                        default_stride = width;
                    }
                    MFVideoArea aperture{};
                    if (SUCCEEDED(cur->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE,
                                               reinterpret_cast<UINT8 *>(&aperture),
                                               sizeof(aperture), nullptr)) &&
                        aperture.Area.cx > 0 && aperture.Area.cy > 0) {
                        width = static_cast<std::uint32_t>(aperture.Area.cx);
                        height = static_cast<std::uint32_t>(aperture.Area.cy);
                    }
                }
                MFT_OUTPUT_STREAM_INFO info{};
                if (SUCCEEDED(mft->GetOutputStreamInfo(0, &info))) {
                    output_provides_samples =
                        (info.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES |
                                         MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;
                }
                return true;
            }
        }
    }

    bool init(std::shared_ptr<WmfVideoDevice> dev) {
        video = std::move(dev);
        if (!video->ensure_started()) return false;
        HRESULT hr = CoCreateInstance(CLSID_CMSH264DecoderMFT, nullptr, CLSCTX_INPROC_SERVER,
                                      IID_PPV_ARGS(&mft));
        if (FAILED(hr) || !mft) return false;

        ComPtr<IMFMediaType> in_type;
        if (FAILED(MFCreateMediaType(&in_type))) return false;
        if (FAILED(in_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video)) ||
            FAILED(in_type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264)) ||
            FAILED(mft->SetInputType(0, in_type.Get(), 0))) {
            return false;
        }
        if (!select_nv12_output()) return false;
        mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
        mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
        streaming_started = true;
        return true;
    }

    void flush() {
        release_pictures();
        if (mft) {
            mft->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
            mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
        }
        draining = false;
    }

    bool upload_direct_nv12(std::uint32_t base, const std::uint8_t *nv12,
                            std::uint32_t src_stride, std::uint32_t src_height) {
        const auto *mode = std::getenv("DIABOLIK_ZERO_COPY");
        const auto *gpu_flag = std::getenv("DIABOLIK_GPU_VIDEO");
        if (!gpu_flag) gpu_flag = std::getenv("DIABOLIK_GPU_GXM");
        if ((mode && *mode == '0') || (gpu_flag && (!*gpu_flag || *gpu_flag == '0'))) return false;
        if (!video->shared || !video->shared->gpu) return false;
        auto *device = static_cast<ID3D11Device *>(video->shared->gpu->decoder_device());
        if (!device) return false;

        std::shared_ptr<WmfTextureSlot> slot;
        for (const auto &s : texture_pool) {
            if (s.use_count() == 1) {
                slot = s;
                break;
            }
        }
        if (!slot) {
            if (texture_pool.size() >= 12) return false;
            D3D11_TEXTURE2D_DESC desc{};
            desc.Width = 960;
            desc.Height = 544;
            desc.MipLevels = 1;
            desc.ArraySize = 1;
            desc.Format = DXGI_FORMAT_NV12;
            desc.SampleDesc.Count = 1;
            desc.Usage = D3D11_USAGE_DEFAULT;
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            slot = std::make_shared<WmfTextureSlot>();
            if (FAILED(device->CreateTexture2D(&desc, nullptr, &slot->texture))) return false;
            texture_pool.push_back(slot);
        }
        ComPtr<ID3D11DeviceContext> ctx;
        device->GetImmediateContext(&ctx);
        if (!ctx) return false;
        const std::uint8_t *upload_src = nv12;
        if (src_stride != 960u || src_height != 544u) {
            scratch.resize(960u * 544u * 3u / 2u);
            for (std::uint32_t y = 0; y < 544u; ++y)
                std::memcpy(scratch.data() + y * 960u, nv12 + y * src_stride, 960u);
            const std::uint8_t *src_uv = nv12 + src_stride * src_height;
            std::uint8_t *dst_uv = scratch.data() + 960u * 544u;
            for (std::uint32_t y = 0; y < 272u; ++y)
                std::memcpy(dst_uv + y * 960u, src_uv + y * src_stride, 960u);
            upload_src = scratch.data();
        }
        ctx->UpdateSubresource(slot->texture.Get(), 0, nullptr, upload_src, 960u, 0u);
        return video->shared->gpu->video(base, slot->texture.Get(), 0u, slot);
    }

    bool write_frame(vitarecomp::GuestMemory &mem, std::uint32_t list,
                     const std::uint8_t *nv12, DWORD cur_len, std::int64_t pts) {
        if (!mem.read32(list + 4u)) return false;
        const auto entries = mem.read32(list + 8u);
        if (!entries || !mem.is_mapped(entries, 4u)) return false;
        const auto picture = mem.read32(entries);
        if (!picture || !mem.is_mapped(picture, 100u)) return false;
        const auto format = mem.read32(picture + 4u);
        if (format != 0u && format != 0x20u) return false;
        const bool yuv = format == 0x20u;
        const auto w = width, h = height;
        if (w == 0 || h == 0 || w > 4096 || h > 4096) return false;
        const auto src_stride = default_stride >= w ? default_stride : w;
        const std::uint32_t src_slice_h =
            (src_stride > 0 && cur_len >= src_stride * h * 3u / 2u)
                ? (cur_len * 2u / (3u * src_stride))
                : h;
        const std::uint32_t uv_h = (h + 1u) / 2u;
        const std::size_t need_bytes = static_cast<std::size_t>(src_stride) * (src_slice_h + uv_h);
        const std::size_t actual_src_h = (cur_len >= need_bytes) ? src_slice_h : h;
        if (cur_len < static_cast<std::size_t>(src_stride) * (actual_src_h + uv_h)) return false;

        const auto pitch = mem.read32(picture + 8u);
        if (pitch > 4096u) return false;
        const auto stride = (pitch ? pitch : w) * (yuv ? 1u : 4u);
        const auto base = mem.read32(picture + 60u);
        const auto explicit_uv = mem.read32(picture + 64u);
        const auto plane = stride * h;
        const auto uv = explicit_uv ? explicit_uv : base + plane;
        if (stride < w * (yuv ? 1u : 4u) ||
            !base || !mem.is_mapped(base, stride * h) ||
            (yuv && ((!explicit_uv && uv < base) || !mem.is_mapped(uv, stride * uv_h)))) return false;

        const bool planar = yuv && !explicit_uv && !((w | h | stride) & 1u);
        if (held.erase(base) && video->shared && video->shared->gpu)
            video->shared->gpu->forget_video(base);

        if (planar && w == 960u && h == 544u && stride == 960u &&
            upload_direct_nv12(base, nv12, src_stride, static_cast<std::uint32_t>(actual_src_h))) {
            held.insert(base);
            ++video->frames;
            ++video->direct;
            return finish_picture(mem, picture, list, pts);
        }

        ++video->frames;
        ++video->software;
        const std::uint8_t *src_uv = nv12 + src_stride * actual_src_h;
        if (yuv && !planar) {
            if (src_stride == w && stride == w) {
                mem.write_bytes(base, {nv12, static_cast<std::size_t>(stride) * h});
                mem.write_bytes(uv, {src_uv, static_cast<std::size_t>(stride) * uv_h});
            } else {
                for (std::uint32_t y = 0; y < h; ++y)
                    mem.write_bytes(base + y * stride, {nv12 + y * src_stride, w});
                for (std::uint32_t y = 0; y < uv_h; ++y)
                    mem.write_bytes(uv + y * stride, {src_uv + y * src_stride, w});
            }
        } else if (yuv && planar) {
            // Single-buffer 0x20 feeds GXM 0x90003000 (Y, V, U).
            scratch.resize(plane + plane / 2u);
            for (std::uint32_t y = 0; y < h; ++y)
                std::memcpy(scratch.data() + y * stride, nv12 + y * src_stride, w);
            std::uint8_t *dst_v = scratch.data() + plane;
            std::uint8_t *dst_u = scratch.data() + plane + plane / 4u;
            const std::uint32_t half_stride = stride / 2u;
            const std::uint32_t half_w = w / 2u;
            for (std::uint32_t y = 0; y < uv_h; ++y) {
                const std::uint8_t *row_uv = src_uv + y * src_stride;
                std::uint8_t *rv = dst_v + y * half_stride;
                std::uint8_t *ru = dst_u + y * half_stride;
                for (std::uint32_t x = 0; x < half_w; ++x) {
                    ru[x] = row_uv[x * 2u + 0u];
                    rv[x] = row_uv[x * 2u + 1u];
                }
            }
            mem.write_bytes(base, scratch);
        } else {
            scratch.resize(static_cast<std::size_t>(stride) * h);
            for (std::uint32_t y = 0; y < h; ++y) {
                const std::uint8_t *ry = nv12 + y * src_stride;
                const std::uint8_t *ruv = src_uv + (y / 2u) * src_stride;
                std::uint8_t *dst = scratch.data() + y * stride;
                for (std::uint32_t x = 0; x < w; ++x) {
                    const int c = static_cast<int>(ry[x]) - 16;
                    const int d = static_cast<int>(ruv[(x & ~1u) + 0u]) - 128;
                    const int e = static_cast<int>(ruv[(x & ~1u) + 1u]) - 128;
                    const int yv = 298 * c;
                    dst[x * 4u + 0u] = clamp_u8((yv + 409 * e + 128) >> 8);
                    dst[x * 4u + 1u] = clamp_u8((yv - 100 * d - 208 * e + 128) >> 8);
                    dst[x * 4u + 2u] = clamp_u8((yv + 516 * d + 128) >> 8);
                    dst[x * 4u + 3u] = 255u;
                }
            }
            mem.write_bytes(base, scratch);
        }
        return finish_picture(mem, picture, list, pts);
    }

    bool finish_picture(vitarecomp::GuestMemory &mem, std::uint32_t picture,
                        std::uint32_t list, std::int64_t pts) const {
        mem.write32(picture + 20u, width);
        mem.write32(picture + 24u, height);
        mem.write32(picture + 92u, static_cast<std::uint64_t>(pts) >> 32u);
        mem.write32(picture + 96u, static_cast<std::uint32_t>(pts));
        mem.write32(list, 1u);
        return true;
    }

    // Returns: 1 = wrote frame, 0 = need more input / empty, -1 = error.
    int pull_output(vitarecomp::GuestMemory &mem, std::uint32_t list) {
        for (int attempt = 0; attempt < 4; ++attempt) {
            MFT_OUTPUT_STREAM_INFO info{};
            if (FAILED(mft->GetOutputStreamInfo(0, &info))) return -1;
            const bool provides =
                (info.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES |
                                 MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;
            ComPtr<IMFSample> local_sample;
            MFT_OUTPUT_DATA_BUFFER out{};
            if (!provides) {
                ComPtr<IMFMediaBuffer> buf;
                const DWORD alloc = info.cbSize ? info.cbSize : (4096u * 4096u * 2u);
                if (FAILED(MFCreateSample(&local_sample)) ||
                    FAILED(MFCreateMemoryBuffer(alloc, &buf)) ||
                    FAILED(local_sample->AddBuffer(buf.Get()))) return -1;
                out.pSample = local_sample.Get();
            }
            DWORD status = 0;
            const HRESULT hr = mft->ProcessOutput(0, 1, &out, &status);
            if (out.pEvents) out.pEvents->Release();
            if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
                if (!select_nv12_output()) return -1;
                continue;
            }
            if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) return 0;
            if (FAILED(hr)) return -1;

            ComPtr<IMFSample> got;
            if (provides) got.Attach(out.pSample);
            else got = local_sample;
            if (!got) return -1;

            LONGLONG pts = 0;
            (void)got->GetSampleTime(&pts);
            ComPtr<IMFMediaBuffer> outbuf;
            if (FAILED(got->ConvertToContiguousBuffer(&outbuf))) return -1;
            BYTE *ptr = nullptr;
            DWORD max_len = 0, cur_len = 0;
            if (FAILED(outbuf->Lock(&ptr, &max_len, &cur_len))) return -1;
            const bool ok = write_frame(mem, list, ptr, cur_len, static_cast<std::int64_t>(pts));
            outbuf->Unlock();
            return ok ? 1 : -1;
        }
        return -1;
    }

    bool feed_input(const std::vector<std::uint8_t> &bytes, std::int64_t pts, bool &not_accepting) {
        not_accepting = false;
        ComPtr<IMFSample> sample;
        ComPtr<IMFMediaBuffer> buf;
        if (FAILED(MFCreateSample(&sample)) ||
            FAILED(MFCreateMemoryBuffer(static_cast<DWORD>(bytes.size()), &buf))) return false;
        BYTE *dst = nullptr;
        if (FAILED(buf->Lock(&dst, nullptr, nullptr))) return false;
        std::memcpy(dst, bytes.data(), bytes.size());
        buf->Unlock();
        buf->SetCurrentLength(static_cast<DWORD>(bytes.size()));
        sample->AddBuffer(buf.Get());
        sample->SetSampleTime(static_cast<LONGLONG>(pts));
        const HRESULT hr = mft->ProcessInput(0, sample.Get(), 0);
        if (hr == MF_E_NOTACCEPTING) {
            not_accepting = true;
            return false;
        }
        return SUCCEEDED(hr);
    }
};
} // namespace
#elif defined(VITAHLE_HAS_FFMPEG)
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
#if defined(VITAHLE_HAS_WMF) && defined(_WIN32)
    constexpr std::uint32_t error = 0xFFFFFFFFu;
    auto decoders = std::make_shared<std::unordered_map<std::uint32_t, std::unique_ptr<WmfDecoder>>>();
    auto video = std::make_shared<WmfVideoDevice>();
    video->shared = std::move(shared);
    runtime.register_hle("SceVideodecUser", 0xE82BB69Bu, [decoders, video](auto &, auto &ctx) {
        const auto control = ctx.gpr[1];
        auto decoder = std::make_unique<WmfDecoder>();
        if (!control || !decoder->init(video)) {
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
            it->second->flush();
        }
        ctx.gpr[0] = 0;
    });
    auto decode = [decoders](bool stop, auto &rt, auto &ctx) {
        auto &mem = rt.memory();
        const auto list = ctx.gpr[stop ? 1 : 2];
        const auto it = decoders->find(ctx.gpr[0]);
        ctx.gpr[0] = error;
        if (!list || !mem.is_mapped(list, 12u) || it == decoders->end()) return;
        mem.write32(list, 0);
        auto &dec = *it->second;
        if (stop) {
            if (!dec.draining) {
                dec.mft->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
                dec.draining = true;
            }
            const int got = dec.pull_output(mem, list);
            if (got < 0) return;
            ctx.gpr[0] = 0;
            return;
        }
        const auto au = ctx.gpr[1];
        if (!au || !mem.is_mapped(au, 24u)) return;
        const auto data = mem.read32(au + 16u), size = mem.read32(au + 20u);
        if (!size || size > 0x00400000u || !mem.is_mapped(data, size)) return;
        std::vector<std::uint8_t> bytes(size);
        mem.read_bytes(data, bytes);
        const auto pts = static_cast<std::int64_t>((std::uint64_t{mem.read32(au)} << 32u) | mem.read32(au + 4u));
        bool not_accepting = false;
        if (!dec.feed_input(bytes, pts, not_accepting)) {
            if (!not_accepting) return;
            const int got = dec.pull_output(mem, list);
            if (got < 0) return;
            bool retry_full = false;
            if (!dec.feed_input(bytes, pts, retry_full)) return;
            ctx.gpr[0] = 0;
            return;
        }
        const int got = dec.pull_output(mem, list);
        if (got < 0) return;
        ctx.gpr[0] = 0;
    };
    runtime.register_hle("SceVideodecUser", 0xD6190A06u, [decode](auto &rt, auto &ctx) { decode(false, rt, ctx); });
    runtime.register_hle("SceVideodecUser", 0x9648D853u, [decode](auto &rt, auto &ctx) { decode(true, rt, ctx); });
#elif defined(VITAHLE_HAS_FFMPEG)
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
