#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "gxm_gpu.hpp"
#include "gxm_shaders.hpp"

#include <d3d11_1.h>
#ifdef VITAHLE_HAS_SDL2
#include <SDL2/SDL.h>
#include <SDL2/SDL_system.h>
#endif
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iostream>
#include <list>
#include <optional>
#include <unordered_map>
#include <vector>

namespace vitahle::gxm {
namespace {
using Microsoft::WRL::ComPtr;
using Memory = vitarecomp::GuestMemory;
using Bytes = std::vector<std::uint8_t>;

struct Failure { const char *operation; HRESULT code; };

void check(HRESULT result, const char *operation) {
    if (FAILED(result)) throw Failure{operation, result};
}

void report(Failure failure) {
    std::cerr << "[GXM GPU] " << failure.operation << " failed (0x" << std::hex
              << static_cast<unsigned>(failure.code) << std::dec << "), using software\n";
}

ComPtr<ID3DBlob> compile(const char *entry, const char *profile) {
    ComPtr<ID3DBlob> code, errors;
    auto result = D3DCompile(shaders, sizeof(shaders)-1, "gxm", nullptr, nullptr, entry,
                             profile, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
    if (FAILED(result) && errors)
        std::cerr << "[GXM GPU] " << static_cast<const char *>(errors->GetBufferPointer());
    check(result, entry);
    return code;
}

// Guest AOT stores bypass HLE write notifications. Check the exact bytes, including
// mutable palettes, before reusing an uploaded texture.
bool matches(const Memory &mem, UINT address, std::span<const std::uint8_t> bytes) {
    while (!bytes.empty()) {
        const UINT length = std::min<UINT>(Memory::kPageSize - (address & Memory::kPageMask),
                                           static_cast<UINT>(bytes.size()));
        const auto *data = mem.host_ptr(address);
        if (!data || std::memcmp(data, bytes.data(), length)) return false;
        address += length;
        bytes = bytes.subspan(length);
    }
    return true;
}

bool overlaps(const Image &target, UINT address, UINT size) {
    return target.base < std::uint64_t{address} + size &&
           address < std::uint64_t{target.base} + image_bytes(target);
}

bool same_surface(const Image &a, const Image &b) {
    return a.base == b.base && a.width == b.width && a.height == b.height && a.pitch == b.pitch;
}

// Only elide the initial target upload when the first primitive covers every
// pixel center. Last-pixel movie quads deliberately leave a one-pixel border.
bool covers(const Image &dst, std::span<const Vertex> v, bool fan) {
    if (fan && v.size() == 4) {
        auto corner = [&](int i, float x, float y) {
            return std::abs(v[i].x-x) < .001f && std::abs(v[i].y-y) < .001f;
        };
        return corner(0,0,dst.height) && corner(1,dst.width,dst.height) &&
               corner(2,dst.width,0) && corner(3,0,0);
    }
    if (v.size() != 3) return false;
    int winding = 0;
    for (int i = 0; i < 3; ++i) {
        const auto &a = v[i], &b = v[(i+1)%3];
        for (float x : {.25f, dst.width-.25f}) for (float y : {.25f, dst.height-.25f}) {
            const float e = (b.x-a.x)*(y-a.y) - (b.y-a.y)*(x-a.x);
            if (!std::isfinite(e) || e == 0) return false;
            if (!winding) winding = e > 0 ? 1 : -1;
            if (e * winding < 0) return false;
        }
    }
    return true;
}

struct Constants {
    float sx, sy;
    UINT width, height;
    UINT pitch, rows, layout, kind;
    UINT channels, opaque, palette, pad;
};
static_assert(sizeof(Constants) == 48 && sizeof(Vertex) == 32);

struct Surface {
    Image image;
    ComPtr<ID3D11Texture2D> color, staging;
    D3D11_MAPPED_SUBRESOURCE read_map{};
    Surface *published = nullptr;
    // Zero is synchronized. Equal nonzero versions denote byte-identical
    // GPU contents until either surface receives another draw.
    std::uint64_t version = 0;
    std::optional<UINT> clear;
    ComPtr<ID3D11RenderTargetView> target;
    ComPtr<ID3D11ShaderResourceView> view;
};

// An immutable GPU image may back multiple guest addresses. Only a CPU
// access needs a staging transfer. Copies to rotating targets stay on GPU.
struct Snapshot final : vitarecomp::DeferredImage {
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11Texture2D> color, staging;
    ComPtr<ID3D11ShaderResourceView> view;
    std::uint64_t downloads = 0, generation = 0;
    bool staged = false;
    Bytes hints;

    bool download(std::span<std::uint8_t> pixels) noexcept override {
        if (pixels.size() != 960 * 544 * 4) return false;
        if (!staging) {
            D3D11_TEXTURE2D_DESC d{};
            color->GetDesc(&d);
            d.BindFlags = 0;
            d.Usage = D3D11_USAGE_STAGING;
            d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            ComPtr<ID3D11Device> device;
            context->GetDevice(&device);
            if (FAILED(device->CreateTexture2D(&d, nullptr, &staging))) return false;
        }
        if (!staged) {
            context->CopyResource(staging.Get(), color.Get());
            staged = true;
            ++downloads;
        }
        D3D11_MAPPED_SUBRESOURCE map{};
        if (FAILED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &map))) return false;
        for (unsigned y=0; y<544; ++y)
            std::memcpy(pixels.data() + y*3840, static_cast<const std::uint8_t *>(map.pData) + y*map.RowPitch, 3840);
        context->Unmap(staging.Get(), 0);
        return true;
    }
};

struct Upload {
    UINT address = 0;
    std::uint64_t generation = 0;
    Bytes shadow;
    ComPtr<ID3D11Buffer> buffer;
    ComPtr<ID3D11ShaderResourceView> view;
};

class D3d11 final : public Gpu {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11DeviceContext1> immediate;
    ComPtr<ID3DDeviceContextState> private_state;
    // SDL and the GXM draw pipeline share the immediate device, never state.
    struct Scope {
        D3d11 &gpu;
        ComPtr<ID3DDeviceContextState> saved;
        explicit Scope(D3d11 &g) : gpu(g) {
            if (g.private_state && !g.entered++)
                g.immediate->SwapDeviceContextState(g.private_state.Get(), &saved);
        }
        ~Scope() {
            if (gpu.private_state && !--gpu.entered)
                gpu.immediate->SwapDeviceContextState(saved.Get(), nullptr);
        }
    };
    unsigned entered = 0;
    struct Picture {
        std::uint64_t generation = 0;
        std::shared_ptr<void> owner;
        ComPtr<ID3D11ShaderResourceView> y, uv;
    };
    std::unordered_map<unsigned, Picture> pictures;
    std::uint64_t native = 0, direct = 0;
    ComPtr<ID3D11Buffer> vertex_buffer, constants;
    UINT vertex_capacity = 0;
    std::unordered_map<UINT, ComPtr<ID3D11BlendState>> blends;
    // Limited V draws to an auxiliary surface, the scene and a scanout per frame.
    Surface surfaces[3];
    std::vector<std::shared_ptr<Snapshot>> snapshots;
    ComPtr<ID3D11Texture2D> feedback_color;
    ComPtr<ID3D11ShaderResourceView> feedback_view;
    std::uint64_t deferred = 0, feedback_draws = 0, feedback_copies = 0;
    bool copy_feedback(const Surface &surface);
    void defer(bool unchanged);
    Snapshot *snapshot(const Image &image) const {
        if (!pending || image.width != 960 || image.height != 544 || image.pitch != 960 ||
            image.storage != TextureStorage::Direct || image.swizzle != PixelSwizzle::Abgr ||
            image.tiled || image.swizzled) return nullptr;
        auto *saved = dynamic_cast<Snapshot *>(pending->lookup(image.base));
        return saved && saved->context.Get() == context.Get() ? saved : nullptr;
    }
    std::shared_ptr<Snapshot> last_image[3];
    ComPtr<ID3D11Texture2D> hint_staging;
    std::uint64_t hint_reads = 0, reused_images = 0;
    Surface *bound = nullptr;
    std::uint64_t next_version = 1;
    std::vector<UINT> clear_row;
    Bytes initial;
    std::list<Upload> cache;
    size_t cache_bytes = 0;
    bool disabled = false, stats;
    std::uint64_t uploads = 0, hits = 0, reuses = 0, resolves = 0, movies = 0;
    std::uint64_t copies = 0, readbacks = 0, clear_resolves = 0;

    // A fully overwritten batch depends only on its ordered draws. Surface
    // slots describe dependencies independently of rotating guest addresses.
    Bytes commands, previous;
    bool cacheable = true;
    std::uint64_t repeated = 0;
    void record(const Surface &, const Surface *, const Image &, const Constants &,
                ID3D11BlendState *, std::span<const Vertex>, bool, bool, bool);
    void begin(Memory &, Surface &, const Image &, bool overwrite);
    ID3D11ShaderResourceView *source_view(const Memory &, const Image &, Constants &, const Surface *&);
    ID3D11BlendState *blend(const FragmentProgramInfo &);
    UINT vertices(std::span<const Vertex>, bool fan);
    void release_mapping(Surface &);
    void resolve(Memory &, Surface &);
public:
    D3d11(bool enable_stats, void *renderer);
    bool native_presentation() const override { return private_state.Get() != nullptr; }
    void *decoder_device() const override { return disabled ? nullptr : device.Get(); }
    bool video(unsigned, void *, unsigned, std::shared_ptr<void>) override;
    std::span<const std::uint8_t> hint_pixels(unsigned base) override;
    void forget_video(unsigned base) override { pictures.erase(base); }
    bool present(void *, std::span<const std::uint8_t>, unsigned, int, int, int, int) override;
    ~D3d11() override;
    bool draw(Memory &, const Image &, const Image *, std::span<const Vertex>,
              bool strip, bool fan, const FragmentProgramInfo &) override;
    void finish(Memory &) override;
};

D3d11::D3d11(bool enable_stats, void *renderer) : stats(enable_stats) {
    constexpr D3D_FEATURE_LEVEL levels[]{D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1,
                                         D3D_FEATURE_LEVEL_10_0};
    D3D_FEATURE_LEVEL level{};
#ifdef VITAHLE_HAS_SDL2
    const auto *flag = std::getenv("DIABOLIK_NATIVE_PRESENT");
    if (renderer && (!flag || *flag != '0')) {
        device.Attach(SDL_RenderGetD3D11Device(static_cast<SDL_Renderer *>(renderer)));
        if (device) {
            ComPtr<ID3D11Device1> d;
            device->GetImmediateContext(&context);
            level = device->GetFeatureLevel();
            if (FAILED(device.As(&d)) || FAILED(context.As(&immediate)) ||
                FAILED(d->CreateDeviceContextState(device->GetCreationFlags() & D3D11_CREATE_DEVICE_SINGLETHREADED, &level, 1, D3D11_SDK_VERSION,
                    __uuidof(ID3D11Device), nullptr, &private_state))) {
                device.Reset();
                immediate.Reset();
                context.Reset();
            }
        }
    }
#endif
    if (!device) check(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels, std::size(levels),
                            D3D11_SDK_VERSION, &device, &level, &context), "D3D11CreateDevice");
    const auto vs = compile("vs_main", "vs_4_0"), ps = compile("ps_main", "ps_4_0");
    ComPtr<ID3D11VertexShader> vertex;
    ComPtr<ID3D11PixelShader> pixel;
    check(device->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &vertex), "VS");
    check(device->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &pixel), "PS");
    constexpr D3D11_INPUT_ELEMENT_DESC fields[]{
        {"POSITION",0,DXGI_FORMAT_R32G32_FLOAT,0,0,D3D11_INPUT_PER_VERTEX_DATA,0},
        {"TEXCOORD",0,DXGI_FORMAT_R32G32_FLOAT,0,8,D3D11_INPUT_PER_VERTEX_DATA,0},
        {"COLOR",0,DXGI_FORMAT_R32G32B32A32_FLOAT,0,16,D3D11_INPUT_PER_VERTEX_DATA,0}
    };
    ComPtr<ID3D11InputLayout> layout;
    check(device->CreateInputLayout(fields, std::size(fields), vs->GetBufferPointer(),
                                    vs->GetBufferSize(), &layout), "input layout");
    D3D11_RASTERIZER_DESC desc{};
    desc.FillMode = D3D11_FILL_SOLID;
    desc.CullMode = D3D11_CULL_NONE;
    desc.DepthClipEnable = TRUE;
    ComPtr<ID3D11RasterizerState> raster;
    check(device->CreateRasterizerState(&desc, &raster), "rasterizer");
    D3D11_BUFFER_DESC cb{};
    cb.ByteWidth = sizeof(Constants);
    cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    check(device->CreateBuffer(&cb, nullptr, &constants), "constants");
    Scope scope(*this);
    context->IASetInputLayout(layout.Get());
    context->VSSetShader(vertex.Get(), nullptr, 0);
    context->PSSetShader(pixel.Get(), nullptr, 0);
    context->VSSetConstantBuffers(0, 1, constants.GetAddressOf());
    context->PSSetConstantBuffers(0, 1, constants.GetAddressOf());
    context->RSSetState(raster.Get());
    std::cerr << "[GXM GPU] D3D11 hardware feature level 0x" << std::hex << level << std::dec << '\n';
}

bool D3d11::video(unsigned base, void *texture, unsigned slice, std::shared_ptr<void> frame) {
    if (disabled || !texture || !frame) return false;
    auto *tex = static_cast<ID3D11Texture2D *>(texture);
    D3D11_TEXTURE2D_DESC desc{};
    tex->GetDesc(&desc);
    if (desc.Format != DXGI_FORMAT_NV12 || !(desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) ||
        slice >= desc.ArraySize || desc.Width < 960 || desc.Height < 544) return false;
    Picture picture;
    // Decoder surfaces and slice indices are recycled. A binding is stable
    // only for the lifetime of this particular AVFrame.
    picture.generation = next_version++;
    picture.owner = std::move(frame);
    D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
    srv.Texture2DArray = {0, 1, slice, 1};
    srv.Format = DXGI_FORMAT_R8_UNORM;
    if (FAILED(device->CreateShaderResourceView(tex, &srv, &picture.y))) return false;
    srv.Format = DXGI_FORMAT_R8G8_UNORM;
    if (FAILED(device->CreateShaderResourceView(tex, &srv, &picture.uv))) return false;
    if (pictures.size() >= 12 && !pictures.contains(base)) return false;
    pictures.insert_or_assign(base, std::move(picture));
    return true;
}

std::span<const std::uint8_t> D3d11::hint_pixels(unsigned base) {
    auto *saved = pending ? dynamic_cast<Snapshot *>(pending->lookup(base)) : nullptr;
    if (!saved) return {};
    if (!saved->hints.empty()) return saved->hints;
    if (!hint_staging) {
        D3D11_TEXTURE2D_DESC d{};
        saved->color->GetDesc(&d);
        d.Width = hint_width;
        d.Height = hint_rows;
        d.BindFlags = 0;
        d.Usage = D3D11_USAGE_STAGING;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(device->CreateTexture2D(&d, nullptr, &hint_staging))) return {};
    }
    const D3D11_BOX region{0, hint_y, 0, hint_width, hint_y + hint_rows, 1};
    context->CopySubresourceRegion(hint_staging.Get(), 0, 0, 0, 0, saved->color.Get(), 0, &region);
    D3D11_MAPPED_SUBRESOURCE map{};
    saved->hints.resize(hint_bytes);
    if (FAILED(context->Map(hint_staging.Get(), 0, D3D11_MAP_READ, 0, &map))) {
        saved->hints.clear();
        return {};
    }
    for (unsigned y = 0; y < hint_rows; ++y)
        std::memcpy(saved->hints.data() + y * hint_width * 4,
                    static_cast<const std::uint8_t *>(map.pData) + y * map.RowPitch, hint_width * 4);
    context->Unmap(hint_staging.Get(), 0);
    ++hint_reads;
    return saved->hints;
}

bool D3d11::present(void *renderer, std::span<const std::uint8_t> frame, unsigned base,
                    int x, int y, int w, int h) {
#ifdef VITAHLE_HAS_SDL2
    if (disabled || !private_state || bound || w <= 0 || h <= 0) return false;
    ID3D11ShaderResourceView *view = nullptr;
    if (pending && frame.empty()) {
        if (auto *saved = dynamic_cast<Snapshot *>(pending->lookup(base))) view = saved->view.Get();
    }
    if (!view && frame.size() != 960*544*4) return false;
    for (const auto &s : surfaces) {
        if (view) break;
        if (s.image.base != base || s.image.width != 960 || s.image.height != 544 ||
            s.image.pitch != 960 || !s.published) continue;
        // A CPU write after the display fence takes precedence over GPU pixels.
        const auto &map = s.published->read_map;
        if (!map.pData || map.RowPitch != 3840 || std::memcmp(frame.data(), map.pData, frame.size()))
            return false;
        view = s.view.Get();
        break;
    }
    if (view) {
        auto *out = static_cast<SDL_Renderer *>(renderer);
        // SDL's clear can leave the backbuffer unbound after Present.
        // Queue one covered pixel to select the correct RTV and viewport.
        SDL_Rect inside{x,y,1,1};
        if (SDL_RenderFillRect(out, &inside) < 0 || SDL_RenderFlush(out) < 0) return false;
        ComPtr<ID3D11Device> current;
        current.Attach(SDL_RenderGetD3D11Device(out));
        if (current.Get() != device.Get()) return false;
        ComPtr<ID3D11RenderTargetView> back;
        context->OMGetRenderTargets(1, &back, nullptr);
        if (!back) return false;
        Scope scope(*this);
        constexpr Vertex tri[] = {{0,0,0,0,1,1,1,1},{1920,0,2,0,1,1,1,1},{0,1088,0,2,1,1,1,1}};
        try {
            vertices(tri, false);
        } catch (const Failure &) { return false; }
        Constants c{};
        c.sx = 2.f / 960; c.sy = -2.f / 544;
        c.width = 960; c.height = 544; c.kind = 5; c.opaque = 1;
        const D3D11_VIEWPORT area{float(x), float(y), float(w), float(h), 0, 1};
        context->OMSetRenderTargets(1, back.GetAddressOf(), nullptr);
        context->RSSetViewports(1, &area);
        context->UpdateSubresource(constants.Get(), 0, nullptr, &c, 0, 0);
        context->PSSetShaderResources(1, 1, &view);
        context->OMSetBlendState(nullptr, nullptr, UINT_MAX);
        context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context->Draw(3, 0);
        ID3D11ShaderResourceView *none = nullptr;
        context->PSSetShaderResources(1, 1, &none);
        context->OMSetRenderTargets(0, nullptr, nullptr);
        ++native;
        return true;
    }
#endif
    return false;
}

void D3d11::release_mapping(Surface &s) {
    if (!s.read_map.pData) return;
    context->Unmap(s.staging.Get(), 0);
    s.read_map = {};
}

D3d11::~D3d11() {
    for (auto &s : surfaces) release_mapping(s);
    std::uint64_t downloads = 0;
    for (const auto &s : snapshots) downloads += s->downloads;
    if (stats) std::cerr << "[GXM GPU] deferred=" << deferred << " syncs=" << downloads
                         << " feedback=" << feedback_draws << " feedback_copies=" << feedback_copies
                         << " hints=" << hint_reads << " reused_images=" << reused_images
                         << " snapshots=" << snapshots.size() << " uploads=" << uploads << " hits=" << hits
                         << " surface_reuses=" << reuses << " resolves=" << resolves
                         << " copies=" << copies << " readbacks=" << readbacks
                         << " reused_readbacks=" << repeated
                         << " clear_resolves=" << clear_resolves
                         << " native=" << native << " direct_video=" << direct << " movie_draws=" << movies << '\n';
}

void D3d11::begin(Memory &mem, Surface &active, const Image &dst, bool overwrite) {
    ID3D11ShaderResourceView *none[4]{};
    context->PSSetShaderResources(0, 4, none);
    if (!active.color || active.image.width != dst.width || active.image.height != dst.height) {
        Surface next;
        D3D11_TEXTURE2D_DESC d{};
        d.Width = dst.width;
        d.Height = dst.height;
        d.MipLevels = d.ArraySize = d.SampleDesc.Count = 1;
        d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        check(device->CreateTexture2D(&d, nullptr, &next.color), "color buffer");
        check(device->CreateRenderTargetView(next.color.Get(), nullptr, &next.target), "render target");
        check(device->CreateShaderResourceView(next.color.Get(), nullptr, &next.view), "surface SRV");
        d.Usage = D3D11_USAGE_STAGING;
        d.BindFlags = 0;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        check(device->CreateTexture2D(&d, nullptr, &next.staging), "staging buffer");
        release_mapping(active);
        active = std::move(next);
    }
    active.image = dst;
    if (!active.version && !overwrite) {
        if (auto *saved = snapshot(dst)) {
            context->CopyResource(active.color.Get(), saved->color.Get());
            ++copies;
        } else {
            initial.resize(dst.width * dst.height * 4u);
            for (UINT y=0; y<dst.height; ++y)
                mem.read_bytes(dst.base + y*dst.pitch*4, {initial.data()+y*dst.width*4, dst.width*4});
            context->UpdateSubresource(active.color.Get(), 0, nullptr, initial.data(), dst.width*4, 0);
        }
    }
    const D3D11_VIEWPORT vp{0, 0, float(dst.width), float(dst.height), 0, 1};
    context->RSSetViewports(1, &vp);
    context->OMSetRenderTargets(1, active.target.GetAddressOf(), nullptr);
    bound = &active;
}

ID3D11ShaderResourceView *D3d11::source_view(const Memory &mem, const Image &src, Constants &c,
                                            const Surface *&resident) {
    c.width = src.width;
    c.height = src.height;
    c.pitch = src.pitch;
    c.rows = std::bit_ceil(src.height);
    c.layout = src.tiled ? 1 : src.swizzled ? 2 : 0;
    c.channels = static_cast<UINT>(src.swizzle);
    c.opaque = src.force_opaque;
    c.kind = is_yuv420p3(src.swizzle) ? 4 : 1 + static_cast<UINT>(src.storage);
    if (c.kind == 4) ++movies;
    for (const auto &surface : surfaces) {
        if (surface.version && same_surface(src, surface.image)) {
            resident = &surface;
            c.kind = 5;
            ++reuses;
            return surface.view.Get();
        }
    }

    // A fence ended the previous batch, but the CPU has not touched the image.
    // Key on its contents even when the snapshot pool reuses the same texture.
    if (auto *saved = snapshot(src)) {
        c.kind = 5;
        c.palette = static_cast<UINT>(saved->generation);
        c.pad = static_cast<UINT>(saved->generation >> 32);
        ++reuses;
        return saved->view.Get();
    }
    const UINT bytes = image_bytes(src), aligned = (bytes + 3u) & ~3u;
    const UINT total = aligned + (c.kind == 2 ? 1024u : 0u);
    c.palette = aligned / 4u;
    const auto it = std::find_if(cache.begin(), cache.end(), [&](const Upload &u) {
        return u.address == src.base && u.shadow.size() == total;
    });
    if (it != cache.end()) {
        cache.splice(cache.begin(), cache, it);
        const auto &u = cache.front();
        if (matches(mem, src.base, {u.shadow.data(),bytes}) &&
            (c.kind != 2 || matches(mem, src.palette, {u.shadow.data()+aligned,1024}))) {
            ++hits;
            return u.view.Get();
        }
    } else {
        constexpr size_t budget = 64u * 1024u * 1024u;
        while (!cache.empty() && (cache_bytes + total > budget || cache.size() >= 128)) {
            cache_bytes -= cache.back().shadow.size();
            cache.pop_back();
        }
        Upload u;
        D3D11_BUFFER_DESC d{};
        d.ByteWidth = total;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        check(device->CreateBuffer(&d, nullptr, &u.buffer), "texture buffer");
        D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
        desc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        desc.Format = DXGI_FORMAT_R32_UINT;
        desc.Buffer.NumElements = total / 4;
        check(device->CreateShaderResourceView(u.buffer.Get(), &desc, &u.view), "texture SRV");
        u.address = src.base;
        u.shadow.resize(total);
        cache.push_front(std::move(u));
        cache_bytes += total;
    }
    auto &u = cache.front();
    mem.read_bytes(src.base, {u.shadow.data(), bytes});
    if (c.kind == 2) mem.read_bytes(src.palette, {u.shadow.data()+aligned, 1024});
    context->UpdateSubresource(u.buffer.Get(), 0, nullptr, u.shadow.data(), 0, 0);
    u.generation = ++uploads;
    return u.view.Get();
}

ID3D11BlendState *D3d11::blend(const FragmentProgramInfo &fp) {
    if (!fp.color_func && !fp.alpha_func) return nullptr;
    if (const auto it = blends.find(fp.blend_raw); it != blends.end()) return it->second.Get();
    const auto factor = [](UINT f, bool alpha) {
        constexpr D3D11_BLEND factors[]{
            D3D11_BLEND_ZERO, D3D11_BLEND_ONE, D3D11_BLEND_SRC_COLOR, D3D11_BLEND_INV_SRC_COLOR,
            D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_DEST_COLOR,
            D3D11_BLEND_INV_DEST_COLOR, D3D11_BLEND_DEST_ALPHA, D3D11_BLEND_INV_DEST_ALPHA,
            D3D11_BLEND_SRC_ALPHA_SAT, D3D11_BLEND_INV_SRC_ALPHA
        };
        if (alpha && (f == 2 || f == 3 || f == 6 || f == 7)) f += 2;
        return f < std::size(factors) ? factors[f] : D3D11_BLEND_ONE;
    };
    const auto op = [](UINT func) {
        return func && func <= 5 ? static_cast<D3D11_BLEND_OP>(func) : D3D11_BLEND_OP_ADD;
    };
    D3D11_BLEND_DESC desc{};
    auto &d = desc.RenderTarget[0];
    d.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    d.BlendEnable = TRUE;
    d.BlendOp = op(fp.color_func);
    d.SrcBlend = fp.color_func ? factor(fp.color_src, false) : D3D11_BLEND_ONE;
    d.DestBlend = fp.color_func ? factor(fp.color_dst, false) : D3D11_BLEND_ZERO;
    d.BlendOpAlpha = op(fp.alpha_func);
    d.SrcBlendAlpha = fp.alpha_func ? factor(fp.alpha_src, true) : D3D11_BLEND_ONE;
    d.DestBlendAlpha = fp.alpha_func ? factor(fp.alpha_dst, true) : D3D11_BLEND_ZERO;
    ComPtr<ID3D11BlendState> state;
    check(device->CreateBlendState(&desc, &state), "blend state");
    if (blends.size() >= 256) blends.clear();
    return blends.emplace(fp.blend_raw, std::move(state)).first->second.Get();
}

UINT D3d11::vertices(std::span<const Vertex> verts, bool fan) {
    const UINT count = static_cast<UINT>(fan ? (verts.size()-2)*3 : verts.size());
    if (vertex_capacity < count) {
        D3D11_BUFFER_DESC d{};
        const UINT capacity = std::max(256u, std::bit_ceil(count));
        d.ByteWidth = capacity * sizeof(Vertex);
        d.Usage = D3D11_USAGE_DYNAMIC;
        d.BindFlags = D3D11_BIND_VERTEX_BUFFER;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        check(device->CreateBuffer(&d, nullptr, vertex_buffer.ReleaseAndGetAddressOf()), "vertex buffer");
        vertex_capacity = capacity;
        const UINT stride = sizeof(Vertex), offset = 0;
        context->IASetVertexBuffers(0, 1, vertex_buffer.GetAddressOf(), &stride, &offset);
    }
    D3D11_MAPPED_SUBRESOURCE map{};
    check(context->Map(vertex_buffer.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &map), "map vertices");
    if (fan) {
        auto *out = static_cast<Vertex *>(map.pData);
        for (size_t i=2; i<verts.size(); ++i) {
            *out++ = verts[0];
            *out++ = verts[i-1];
            *out++ = verts[i];
        }
    } else {
        std::memcpy(map.pData, verts.data(), verts.size_bytes());
    }
    context->Unmap(vertex_buffer.Get(), 0);
    return count;
}

void D3d11::record(const Surface &dst, const Surface *src, const Image &image,
                   const Constants &c, ID3D11BlendState *blend_state,
                   std::span<const Vertex> verts, bool strip, bool fan, bool overwrite) {
    if (!cacheable) return;
    // Partial first writes depend on arbitrary guest bytes. Bound command
    // storage even on pathological submissions.
    if ((!dst.version && !overwrite) ||
        commands.size() + verts.size_bytes() + 128 > 512 * 1024) {
        cacheable = false;
        return;
    }
    // source_view checks every byte (including the palette) before reusing
    // the front upload. A new upload always gets a fresh generation number.
    const std::uint64_t key[] = {
        static_cast<std::uint64_t>(&dst - surfaces), image.width, image.height,
        src ? static_cast<std::uint64_t>(src - surfaces + 1) : 0,
        c.kind && c.kind < 5 ? cache.front().generation : 0,
        reinterpret_cast<std::uintptr_t>(blend_state), strip, fan, verts.size()
    };
    const auto append = [&](const void *data, size_t size) {
        const auto *bytes = static_cast<const std::uint8_t *>(data);
        commands.insert(commands.end(), bytes, bytes + size);
    };
    append(key, sizeof(key));
    append(&c, sizeof(c));
    append(verts.data(), verts.size_bytes());
}

bool D3d11::copy_feedback(const Surface &surface) {
    // Only exact 960x544 feedback draws use this scratch texture. D3D11
    // orders successive copies and draws on the same immediate context.
    if (!feedback_view) {
        D3D11_TEXTURE2D_DESC desc{};
        surface.color->GetDesc(&desc);
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(device->CreateTexture2D(&desc, nullptr, feedback_color.ReleaseAndGetAddressOf())) ||
            FAILED(device->CreateShaderResourceView(feedback_color.Get(), nullptr, &feedback_view)))
            return false;
    }
    // Clear the previous sample before copying. Keep the current render
    // target and the rest of the batch intact.
    ID3D11ShaderResourceView *none = nullptr;
    context->PSSetShaderResources(1, 1, &none);
    if (bound == &surface) context->OMSetRenderTargets(0, nullptr, nullptr);
    context->CopyResource(feedback_color.Get(), surface.color.Get());
    if (bound == &surface) context->OMSetRenderTargets(1, surface.target.GetAddressOf(), nullptr);
    ++feedback_copies;
    return true;
}

bool D3d11::draw(Memory &mem, const Image &dst, const Image *src, std::span<const Vertex> verts,
                 bool strip, bool fan, const FragmentProgramInfo &fp) {
    if (disabled) return false;
    Scope scope(*this);
    // Limited V sometimes samples the previous full frame while blending
    // back into the same address. Keep partial and reinterpreted aliases on
    // the scalar path. An exact alias can read an active producer or the
    // snapshot from the previous fence, never the bound render target.
    const bool feedback = src && same_surface(dst, *src) &&
        src->width == 960 && src->height == 544 && src->pitch == 960 &&
        src->storage == TextureStorage::Direct && src->swizzle == PixelSwizzle::Abgr &&
        !src->tiled && !src->swizzled;
    if (src && !feedback && (overlaps(dst, src->base, image_bytes(*src)) ||
        (src->storage == TextureStorage::Indexed8 && overlaps(dst, src->palette, 1024)))) return false;
    if ((fp.alpha_func && (fp.alpha_src == 10 || fp.alpha_dst == 10)) ||
        (fp.color_func && fp.color_dst == 10)) return false;
    try {
        Surface *active = nullptr, *available = nullptr;
        bool sync = false;
        for (auto &surface : surfaces) {
            if (!surface.version) {
                available = &surface;
                continue;
            }
            const auto &target_image = surface.image;
            if (same_surface(target_image, dst)) active = &surface;
            else if (overlaps(target_image, dst.base, image_bytes(dst))) sync = true;
            // Aliased or reinterpreted surfaces must be materialized before sampling.
            if (src && overlaps(target_image, src->base, image_bytes(*src)) &&
                !(same_surface(target_image, *src) && src->storage == TextureStorage::Direct &&
                  !src->tiled && !src->swizzled && src->swizzle == PixelSwizzle::Abgr)) sync = true;
            if (src && src->storage == TextureStorage::Indexed8 &&
                overlaps(target_image, src->palette, 1024)) sync = true;
        }
        if (!active) active = available;
        if (sync || !active) {
            finish(mem);
            if (disabled) return false;
            active = &surfaces[0];
        }
        if (feedback) {
            if (active->version ? !copy_feedback(*active) : !snapshot(*src)) return false;
            ++feedback_draws;
        }
        Constants c{};
        c.sx = 2.f / dst.width;
        c.sy = -2.f / dst.height;
        const Surface *resident = nullptr;
        ID3D11ShaderResourceView *views[4]{};
        const auto movie = src && src->swizzle == PixelSwizzle::Yvu420p3 &&
                           src->width == 960 && src->height == 544 && src->pitch == 960
                         ? pictures.find(src->base) : pictures.end();
        if (movie != pictures.end()) {
            c.kind = 6;
            // These constant slots are unused by the NV12 shader. Include
            // the frame identity in the exact batch comparison.
            c.palette = static_cast<UINT>(movie->second.generation);
            c.pad = static_cast<UINT>(movie->second.generation >> 32);
            c.width = src->width;
            c.height = src->height;
            views[2] = movie->second.y.Get();
            views[3] = movie->second.uv.Get();
            ++direct;
            ++movies;
        } else if (src) {
            auto *view = source_view(mem, *src, c, resident);
            views[c.kind == 5] = resident == active ? feedback_view.Get() : view;
        }
        const auto state = blend(fp);
        const bool overwrite = !state && covers(dst, verts, fan);
        record(*active, resident, dst, c, state, verts, strip, fan, overwrite);
        if (bound != active) begin(mem, *active, dst, overwrite);
        // Only a full, unmodulated, unflipped ABGR fan can bypass sampling.
        // Keep both GPU textures so later effects can modify either independently.
        if (resident && resident != active && overwrite && fan && verts.size() == 4 && !c.opaque &&
            dst.width == c.width && dst.height == c.height &&
            std::all_of(verts.begin(), verts.end(), [&](const Vertex &v) {
                return v.r == 1 && v.g == 1 && v.b == 1 && v.a == 1 &&
                    v.u == (v.x > .5f ? 1.f : 0.f) && v.v == (v.y > .5f ? 1.f : 0.f);
            })) {
            context->OMSetRenderTargets(0, nullptr, nullptr);
            context->CopyResource(active->color.Get(), resident->color.Get());
            context->OMSetRenderTargets(1, active->target.GetAddressOf(), nullptr);
            active->version = resident->version;
            active->clear = resident->clear;
            ++copies;
            return true;
        }
        if (!src && overwrite && std::all_of(verts.begin()+1, verts.end(), [&](const auto &v) {
                return v.r == verts[0].r && v.g == verts[0].g && v.b == verts[0].b && v.a == verts[0].a;
            })) {
            const auto &v = verts.front();
            const float color[]{v.r, v.g, v.b, v.a};
            context->ClearRenderTargetView(active->target.Get(), color);
            active->version = next_version++;
            active->clear.reset();
            // Only endpoints have exact UNORM bytes regardless of driver rounding.
            if (std::all_of(std::begin(color), std::end(color), [](float x) { return x == 0 || x == 1; }))
                active->clear = (v.r ? 0xFFu : 0u) | (v.g ? 0xFF00u : 0u) |
                                (v.b ? 0xFF0000u : 0u) | (v.a ? 0xFF000000u : 0u);
            return true;
        }
        const auto count = vertices(verts, fan);
        context->UpdateSubresource(constants.Get(), 0, nullptr, &c, 0, 0);
        context->PSSetShaderResources(0, 4, views);
        context->OMSetBlendState(state, nullptr, UINT_MAX);
        context->IASetPrimitiveTopology(strip ? D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP :
                                                D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context->Draw(count, 0);
        active->version = next_version++;
        active->clear.reset();
        return true;
    } catch (const Failure &err) {
        report(err);
        cacheable = false;
        disabled = true;
        return false;
    }
}

void D3d11::resolve(Memory &mem, Surface &surface) {
    const UINT row = surface.image.width * 4;
    const auto version = surface.version;
    // Only the dedicated staging copy stays mapped. The draw target remains
    // available to D3D11. Unmap before the next copy, resize or destruction.
    auto &map = surface.read_map;
    if (!map.pData)
        check(context->Map(surface.staging.Get(), 0, D3D11_MAP_READ, 0, &map), "readback");
    auto *pixels = static_cast<const std::uint8_t *>(map.pData);
    for (auto &s : surfaces) {
        if (s.version != version) continue;
        const auto &dst = s.image;
        if (dst.width == dst.pitch && map.RowPitch == row)
            mem.write_bytes(dst.base, {pixels, row*dst.height});
        else for (UINT y=0; y<dst.height; ++y)
            mem.write_bytes(dst.base + y*dst.pitch*4, {pixels+y*map.RowPitch, row});
        s.published = &surface;
        s.version = 0;
        ++resolves;
    }
}

void D3d11::defer(bool unchanged) {
    if (!unchanged) for (auto &image : last_image) image.reset();
    for (auto &s : surfaces) {
        if (!s.version || s.clear || s.image.width != 960 || s.image.height != 544 ||
            s.image.pitch != 960 || (s.image.base & Memory::kPageMask)) continue;
        // The renderer can reuse its own targets immediately after this
        // fence. Keep one independent texture per live image, bounded to 8.
        auto &last = last_image[&s - surfaces];
        auto next = last;
        if (!next) {
            for (auto &entry : snapshots) {
                if (entry.use_count() == 1) { next = entry; break; }
            }
        }
        if (!next) {
            if (snapshots.size() >= 8) return;
            next = std::make_shared<Snapshot>();
            next->context = context;
            D3D11_TEXTURE2D_DESC d{};
            s.color->GetDesc(&d);
            d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            if (FAILED(device->CreateTexture2D(&d, nullptr, &next->color)) ||
                FAILED(device->CreateShaderResourceView(next->color.Get(), nullptr, &next->view))) return;
            snapshots.push_back(next);
        }
        const auto version = s.version;
        bool published = false;
        for (auto &dst : surfaces) {
            if (dst.version != version || dst.image.pitch != 960 ||
                !pending->publish(dst.image.base, 960*544*4, next)) continue;
            if (!published && !last) {
                next->generation = next_version++;
                next->staged = false;
                next->hints.clear();
                context->CopyResource(next->color.Get(), s.color.Get());
            }
            published = true;
            release_mapping(dst);
            dst.version = 0;
            ++deferred;
        }
        if (published && last) ++reused_images;
        if (published) last = std::move(next);
    }
}

void D3d11::finish(Memory &mem) {
    if (!bound) return;
    Scope scope(*this);
    ID3D11ShaderResourceView *none[4]{};
    context->PSSetShaderResources(0, 4, none);
    context->OMSetRenderTargets(0, nullptr, nullptr);
    bound = nullptr;
    // Reuse the previous staging textures only on an exact match. Still
    // publish every destination, including rotated and CPU-modified buffers.
    for (auto &s : surfaces) s.published = nullptr;
    const bool unchanged = cacheable && !commands.empty() && commands == previous;
    if (pending) defer(unchanged);
    previous.clear();
    if (cacheable) commands.swap(previous);
    commands.clear();
    cacheable = true;
    // Stage each distinct image once and publish exact clears while copies run.
    for (auto &s : surfaces) {
        if (!s.version || s.clear) continue;
        if (std::any_of(surfaces, &s, [&](const Surface &prev) { return prev.version == s.version; }))
            continue;
        if (unchanged && s.read_map.pData) {
            ++repeated;
            continue;
        }
        release_mapping(s);
        context->CopyResource(s.staging.Get(), s.color.Get());
        ++readbacks;
    }
    try {
        for (auto &s : surfaces) {
            if (!s.version || !s.clear) continue;
            const auto &dst = s.image;
            if (!*s.clear && dst.pitch == dst.width) {
                mem.zero_bytes(dst.base, dst.width * dst.height * 4u);
            } else {
                clear_row.assign(dst.width, *s.clear);
                const auto *pixels = reinterpret_cast<const std::uint8_t *>(clear_row.data());
                for (UINT y=0; y<dst.height; ++y)
                    mem.write_bytes(dst.base + y*dst.pitch*4, {pixels, dst.width*4});
            }
            s.version = 0;
            ++resolves;
            ++clear_resolves;
        }
        for (auto &s : surfaces) {
            if (s.version) resolve(mem, s);
            if (previous.empty() && !private_state) release_mapping(s);
        }
    } catch (const Failure &err) {
        report(err);
        for (auto &s : surfaces) s.version = 0;
        disabled = true;
    }
}

} // namespace

std::unique_ptr<Gpu> create_gpu(bool stats, void *renderer) {
    try {
        return std::make_unique<D3d11>(stats, renderer);
    } catch (const Failure &err) {
        report(err);
        return {};
    }
}

} // namespace vitahle::gxm
