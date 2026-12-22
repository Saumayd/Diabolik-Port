#pragma once

#include "../hle/src/gxm_gpu.hpp"

#include <cstdlib>
#include <stdexcept>

inline void test_gpu_feedback() {
#ifdef _WIN32
    using namespace vitahle::gxm;
    const auto *flag = std::getenv("DIABOLIK_GPU_GXM");
    if (flag && *flag == '0') return;
    vitarecomp::GuestMemory mem;
    auto gpu = create_gpu(false, nullptr);
    if (!gpu) return;
    auto &pending = gpu->pending;
    pending = std::make_shared<vitarecomp::DeferredWrites>(mem);
    constexpr unsigned base = vitarecomp::GuestMemory::kDefaultCdramBase;
    constexpr unsigned bytes = 960 * 544 * 4;
    mem.map_fixed(base, 2 * bytes, "feedback", vitarecomp::MemBlockType::UserCdramRw);
    const Image a{base,960,544,960}, b{base+bytes,960,544,960};
    Vertex quad[] = {{0,544,0,1,1,1,1,1},{960,544,1,1,1,1,1,1},
                     {960,0,1,0,1,1,1,1},{0,0,0,0,1,1,1,1}};
    auto draw = [&](const Image &dst, const Image *src, float red) {
        for (auto &v : quad) v.r = red;
        if (!gpu->draw(mem,dst,src,quad,false,true,{}))
            throw std::runtime_error("GPU feedback unexpectedly fell back");
    };
    constexpr float mid = 128.f / 255.f;
    // A white clear would have no deferred snapshot if forced through a
    // fence. Keep an unrelated surface active to detect premature flushes.
    draw(a,nullptr,1);
    draw(b,nullptr,mid);
    draw(a,&a,mid);
    quad[1].x = quad[2].x = 480;
    draw(a,&a,mid);
    quad[1].x = quad[2].x = 960;
    draw(a,&a,1);
    if (pending->lookup(a.base) || pending->lookup(b.base))
        throw std::runtime_error("feedback flushed an active batch");
    gpu->finish(mem);
    if (mem.read32(a.base) != 0xffffff40 || mem.read32(a.base+bytes-4) != 0xffffff80 ||
        mem.read32(b.base) != 0xffffff80)
        throw std::runtime_error("feedback lost a prior draw or changed unrelated pixels");

    // Active feedback also works with synchronous publication.
    pending.reset();
    draw(a,nullptr,mid);
    draw(a,&a,mid);
    gpu->finish(mem);
    if (mem.read32(a.base) != 0xffffff40)
        throw std::runtime_error("synchronous feedback lost the active target");
#endif
}
