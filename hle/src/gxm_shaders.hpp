#pragma once

namespace vitahle::gxm {

// The typed buffer preserves guest packing, including padding and small mip tails.
// Keep the sampling math in sync with the scalar reference in sce_gxm.cpp.
inline constexpr char shaders[] = R"hlsl(
cbuffer Draw : register(b0) {
    float2 scale;
    uint2 extent;
    uint pitch, rows, layoutMode, kind;
    uint channels, opaque, palette, pad;
};
Buffer<uint> texels : register(t0);
Texture2D<float4> surface : register(t1);
Texture2DArray<float> luma : register(t2);
Texture2DArray<float2> chroma : register(t3);

struct Varying {
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
    float4 color : COLOR0;
};
Varying vs_main(float2 p : POSITION, float2 uv : TEXCOORD0, float4 color : COLOR0) {
    Varying v;
    v.position = float4(p * scale + float2(-1, 1), 0, 1);
    v.uv = uv;
    v.color = color;
    return v;
}

uint byteAt(uint i) {
    return (texels[i >> 2] >> ((i & 3u) * 8u)) & 255u;
}
uint spread(uint n) {
    n = (n | (n << 8)) & 0x00FF00FFu;
    n = (n | (n << 4)) & 0x0F0F0F0Fu;
    n = (n | (n << 2)) & 0x33333333u;
    return (n | (n << 1)) & 0x55555555u;
}
uint morton(uint2 p, uint w, uint h) {
    uint side = min(w,h), mask = side - 1u;
    return ((p.x | p.y) & ~mask) * side + (spread(p.x & mask) << 1) + spread(p.y & mask);
}
uint3 rgb565(uint c) {
    uint3 v = uint3(c >> 11, (c >> 5) & 63u, c & 31u);
    return (v << uint3(3,2,3)) | (v >> uint3(2,4,2));
}
float4 bc1(uint2 p) {
    uint i = 2u * morton(p >> 2, (pitch + 3u) >> 2, (rows + 3u) >> 2);
    uint block = texels[i], a = block & 65535u, b = block >> 16;
    uint code = (texels[i+1] >> (2u * (4u*(p.y&3u) + (p.x&3u)))) & 3u;
    uint3 x = rgb565(a), y = rgb565(b);
    if (code == 0) return float4(x,255);
    if (code == 1) return float4(y,255);
    if (a <= b) return code == 2 ? float4((x+y)/2u,255) : float4(0,0,0,0);
    return float4((code == 2 ? x+x+y : x+y+y)/3u,255);
}
float4 yuv(uint2 p) {
    uint size = pitch * extent.y;
    uint uv = size + (p.y >> 1) * (pitch >> 1) + (p.x >> 1);
    int y = byteAt(p.y * pitch + p.x), a = byteAt(uv), b = byteAt(uv + size/4u);
    if ((y | a | b) == 0) return float4(0,0,0,255);
    int u = (channels == 4 ? a : b) - 128;
    int v = (channels == 4 ? b : a) - 128;
    int3 rgb = (298 * (y-16) + int3(409*v, -100*u-208*v, 516*u) + 128) >> 8;
    return float4(clamp(rgb,0,255),255);
}
float4 sampleGuest(uint2 p) {
    if (kind == 5) return surface.Load(int3(p,0)) * 255.0;
    if (kind == 6) {
        int y = int(luma.Load(int4(p,0,0)) * 255 + 0.5);
        int2 uv = int2(chroma.Load(int4(p >> 1,0,0)) * 255 + 0.5) - 128;
        int3 rgb = (298 * (y-16) + int3(409*uv.y, -100*uv.x-208*uv.y, 516*uv.x) + 128) >> 8;
        return float4(clamp(rgb,0,255),255);
    }
    if (kind == 4) return yuv(p);
    if (kind == 3) return bc1(p);
    uint i = p.y * pitch + p.x;
    if (layoutMode == 1) {
        uint tile = (p.y >> 5) * (pitch >> 5) + (p.x >> 5);
        i = tile * 1024u + (p.y & 31u) * 32u + (p.x & 31u);
    } else if (layoutMode == 2) {
        i = morton(p,pitch,rows);
    }
    uint c = kind == 2 ? texels[palette + byteAt(i)] : texels[i];
    float4 rgba = (c >> uint4(0,8,16,24)) & 255u;
    if (channels == 1) return rgba.bgra;
    if (channels == 2) return rgba.abgr;
    if (channels == 3) return rgba.gbar;
    return rgba;
}
float4 ps_main(Varying v) : SV_Target {
    float4 c = 255.0;
    [branch] if (kind != 0) {
        uint2 p = min(uint2(saturate(v.uv) * extent), extent - 1u);
        c = sampleGuest(p);
        if (opaque) c.a = 255.0;
    }
    return floor(c * saturate(v.color) + 0.5) / 255.0;
}
)hlsl";

} // namespace vitahle::gxm
