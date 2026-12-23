#include "vitahle/hle_runtime.hpp"
#include "audio_queue.hpp"
#include "playback_volume.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string_view>
#include <unordered_map>
#include <vector>
#ifdef VITAHLE_HAS_SDL2
#include <SDL2/SDL.h>
#endif

namespace vitahle {
namespace {
const bool trace_audio = std::getenv("DIABOLIK_AUDIO_TRACE") != nullptr;
const bool audio_stats = trace_audio || [] {
    const auto *flag = std::getenv("DIABOLIK_AUDIO_STATS");
    return flag && *flag && *flag != '0';
}();
constexpr unsigned frames_per_update = 256;
constexpr unsigned device_frames = 512;
using PcmBlock = std::array<std::int16_t, frames_per_update * 2>;

struct Port {
    unsigned frames{}, rate{}, channels{};
    int gain[2]{32768, 32768};
    PlaybackGain master{playback_volume};
    std::vector<std::int16_t> samples;
    AudioQueue queue;
    unsigned periods{}, audible{}, submitted{}, dropped{}, max_queued{};
    int peak_sample{};
    using Clock = std::chrono::steady_clock;
    Clock::time_point previous{};
    Clock::duration longest_gap{};
#ifdef VITAHLE_HAS_SDL2
    SDL_AudioDeviceID device{};
#endif
    ~Port() {
        if (audio_stats && periods)
            std::fprintf(stderr, "[AUDIO] port blocks=%u nonzero=%u peak=%d queued=%u dropped=%u "
                         "empty=%u target=%u max_queue_ms=%.1f max_gap_ms=%.1f\n",
                         periods, audible, peak_sample, submitted, dropped, queue.empty, queue.target,
                         1000.0 * max_queued / (2 * channels * rate),
                         std::chrono::duration<double, std::milli>(longest_gap).count());
#ifdef VITAHLE_HAS_SDL2
        if (device && SDL_WasInit(SDL_INIT_AUDIO)) SDL_CloseAudioDevice(device);
#endif
    }

    void open(vitarecomp::Runtime &rt) {
        samples.resize(frames * channels);
        queue.configure(rate, frames, device_frames);
#ifdef VITAHLE_HAS_SDL2
        const auto *driver = std::getenv("SDL_AUDIODRIVER");
        auto *window = static_cast<SDL_Window *>(rt.sdl_window());
        if ((!window || SDL_GetWindowFlags(window) & SDL_WINDOW_HIDDEN) &&
            !(driver && std::string_view(driver) == "dummy")) return;
        SDL_AudioSpec spec{};
        spec.freq = rate;
        spec.channels = static_cast<Uint8>(channels);
        spec.format = AUDIO_S16SYS;
        spec.samples = device_frames;
        if (SDL_WasInit(SDL_INIT_AUDIO) || SDL_InitSubSystem(SDL_INIT_AUDIO) == 0)
            device = SDL_OpenAudioDevice(nullptr, 0, &spec, nullptr, 0);
        if (!device) std::fprintf(stderr, "Audio disabled: %s\n", SDL_GetError());
        else if (trace_audio) std::fprintf(stderr, "[AUDIO] %s %u Hz %u channels\n",
                                          SDL_GetCurrentAudioDriver(), rate, channels);
#else
        (void)rt;
#endif
    }

    unsigned submit(vitarecomp::Runtime &rt, unsigned data) {
        const auto period = static_cast<unsigned>(1000000ull * frames / rate);
        const auto bytes = static_cast<unsigned>(samples.size() * 2);
        if (!data) return period;
        rt.memory().read_bytes(data, {reinterpret_cast<std::uint8_t *>(samples.data()), bytes});
        master.update(playback_volume, rate);
        if (!master.full() || gain[0] != PlaybackGain::unity || gain[1] != PlaybackGain::unity) {
            for (unsigned i = 0; i < frames; ++i) {
                const int level = master.next();
                for (unsigned c = 0; c < channels; ++c) {
                    auto &sample = samples[i * channels + c];
                    const int channel = gain[c] * level / PlaybackGain::unity;
                    sample = static_cast<std::int16_t>(sample * channel / PlaybackGain::unity);
                }
            }
        }
        if (audio_stats) {
            const auto now = Clock::now();
            if (periods) longest_gap = std::max(longest_gap, now - previous);
            previous = now;
            int peak = 0;
            for (auto sample : samples) peak = std::max(peak, std::abs(int(sample)));
            peak_sample = std::max(peak_sample, peak);
            ++periods;
            if (peak) ++audible;
            if (trace_audio && (periods % 2000 == 1 || (peak && (audible <= 5 || audible % 500 == 0))))
                std::fprintf(stderr, "[AUDIO] blocks=%u nonzero=%u peak=%d gain=%d empty=%u target=%u\n",
                             periods, audible, peak, gain[0], queue.empty, queue.target);
        }
#ifdef VITAHLE_HAS_SDL2
        if (device) {
            const unsigned queued = SDL_GetQueuedAudioSize(device);
            // Software draws can hold the guest scheduler for several audio
            // periods. Replenish in bursts on the guest thread, never from SDL.
            const auto status = SDL_GetAudioDeviceStatus(device);
            queue.observe(rate, frames, !queued && status == SDL_AUDIO_PLAYING);
            if (queued >= bytes * (queue.limit + 4)) {
                // A stalled output device must not block the guest indefinitely.
                ++dropped;
            } else if (SDL_QueueAudio(device, samples.data(), bytes) < 0) {
                ++dropped;
                std::fprintf(stderr, "Audio queue failed: %s\n", SDL_GetError());
                SDL_CloseAudioDevice(device);
                device = 0;
                return period;
            } else if (audio_stats) {
                ++submitted;
                max_queued = std::max(max_queued, queued + bytes);
            }
            const auto delay = queue.delay(queued, bytes, period);
            if (delay && status == SDL_AUDIO_PAUSED)
                SDL_PauseAudioDevice(device, 0);
            // Guest delays in fast mode are quartered. Keep the device clock
            // independent of the display speed and bound the outstanding audio.
            static const bool fast = std::getenv("DIABOLIK_FAST") != nullptr;
            return fast ? delay * 4 : delay;
        }
#endif
        return period;
    }
};

struct Voice {
    unsigned params{}, callback{}, userdata{}, index{}, offset{}, generated{}, consumed{};
    // A refill callback can pause between descriptors in a single rate step.
    unsigned skip_frames{};
    double fraction{};
    bool active{}, paused{};
};

struct Mixer {
    std::unordered_map<unsigned, Voice> voices;
    std::unordered_map<unsigned, std::int32_t> patch_blocks;
    unsigned patch_creates{}, patch_releases{};
    PcmBlock master{};
    unsigned system{};
    unsigned starts{}, swaps{}, updates{}, peak_players{}, invalid_buffers{};
    unsigned long long clipped{};

    ~Mixer() {
        if (audio_stats && updates)
            std::fprintf(stderr, "[AUDIO] mixer updates=%u pcm_starts=%u peak_players=%u "
                         "callbacks=%u invalid_buffers=%u clipped_samples=%llu "
                         "patch_creates=%u patch_releases=%u live_patches=%zu\n",
                         updates, starts, peak_players, swaps, invalid_buffers, clipped,
                         patch_creates, patch_releases, patch_blocks.size());
    }

    void notify(vitarecomp::Runtime &rt, const vitarecomp::ArmContext &ctx, unsigned id,
                const Voice &v, unsigned reason, unsigned previous, unsigned buffer) {
        if (!v.callback || !rt.can_dispatch(v.callback) || ctx.sp() < 32) return;
        const auto args = (ctx.sp() - 32u) & ~7u;
        auto &mem = rt.memory();
        if (!mem.is_mapped(args, 32)) return;
        const std::array<unsigned, 7> fields{system, id, 0, reason, previous, buffer, v.userdata};
        for (unsigned i = 0; i < fields.size(); ++i) mem.write32(args + 4*i, fields[i]);
        auto call = ctx;
        call.set_sp(args);
        call.set_lr(0xFFFFFFFEu);
        call.gpr[0] = args;
        if (audio_stats) ++swaps;
        if (trace_audio && swaps <= 6)
            std::fprintf(stderr,"[AUDIO] callback=%x voice=%x old=%u buffer=%x\n",v.callback,id,previous,buffer);
        rt.dispatch_call(v.callback, call);
    }

    void update(vitarecomp::Runtime &rt, const vitarecomp::ArmContext &ctx) {
        auto &mem = rt.memory();
        const auto pcm = mem.aot_fast_view();
        std::array<int, frames_per_update * 2> mix{};
        // Callbacks can yield the scheduler and register more voices.
        std::vector<unsigned> playing;
        for (const auto &[id, v] : voices)
            if (v.active && !v.paused && v.params) playing.push_back(id);
        unsigned players = 0;
        for (const auto id : playing) {
            auto &v = voices.at(id);
            const auto p = v.params;
            if (!mem.is_mapped(p, 84) || (mem.read32(p) & 0xffff) != 0x5ce6 || mem.read8(p + 79)) continue;
            const auto channels = mem.read8(p + 76);
            if (channels != 1 && channels != 2) continue;
            const auto step = std::bit_cast<float>(mem.read32(p + 56)) *
                              std::bit_cast<float>(mem.read32(p + 60)) / 48000.0;
            if (!(step > 0 && step <= 8)) continue;
            const auto stride = 2u * channels;
            unsigned frame = 0;
            while ((frame < frames_per_update || v.skip_frames) && v.active && !v.paused) {
                if (v.index >= 4) { v.active = false; break; }
                const auto desc = p + 8 + v.index * 12;
                const auto addr = mem.read32(desc), size = mem.read32(desc + 4);
                if (!addr || size < stride || size > 0x1000000 || v.offset > size - stride ||
                    addr > UINT32_MAX - size) {
                    ++invalid_buffers;
                    v.active = false;
                    break;
                }
                // A fast playback step may cross several short PCM descriptors.
                // Account only for bytes consumed and notify each refill before
                // reading the next descriptor, even on the final output frame.
                const auto end = size - (size - v.offset) % stride;
                if (v.skip_frames) {
                    const auto skip = std::min(v.skip_frames, (end - v.offset) / stride);
                    v.offset += skip * stride;
                    v.consumed += skip * stride;
                    v.skip_frames -= skip;
                }
                // No guest callback runs inside this loop. Validate at most
                // the remaining 8x playback span (8 KiB for stereo) once.
                // A truncated descriptor can still have a playable prefix.
                const auto span = std::min(end - v.offset, (frames_per_update - frame) * 8u * stride);
                const bool mapped = mem.is_mapped(addr + v.offset, span);
                while (frame < frames_per_update && v.offset < end) {
                    if (!mapped && !mem.is_mapped(addr + v.offset, stride)) {
                        ++invalid_buffers;
                        v.active = false;
                        break;
                    }
                    const auto left = static_cast<std::int16_t>(pcm.load16(addr + v.offset));
                    mix[frame * 2] += left;
                    mix[frame * 2 + 1] += channels == 1 ? left :
                        static_cast<std::int16_t>(pcm.load16(addr + v.offset + 2));
                    ++frame;
                    ++v.generated;
                    v.fraction += step;
                    const auto advanced = static_cast<unsigned>(v.fraction);
                    v.fraction -= advanced;
                    const auto used = std::min(advanced * stride, end - v.offset);
                    v.offset += used;
                    v.consumed += used;
                    if (used < advanced * stride) v.skip_frames = advanced - used / stride;
                }
                if (v.offset != end) break;
                const auto old = v.index;
                v.index = mem.read16(desc + 10);
                v.offset = 0;
                if (v.index >= 4) v.active = false;
                notify(rt, ctx, id, v, v.active ? 1 : 0, old, addr);
                if (!v.generated || v.params != p) break; // callback restarted or replaced the player
            }
            if (frame) ++players;
        }
        for (unsigned i = 0; i < master.size(); ++i)
            master[i] = static_cast<std::int16_t>(std::clamp(mix[i], -32768, 32767));
        if (audio_stats) {
            ++updates;
            peak_players = std::max(peak_players, players);
            for (unsigned i = 0; i < master.size(); ++i)
                clipped += mix[i] != master[i];
        }
    }
};
std::uint32_t alloc_ngs_handle(vitarecomp::Runtime &rt, const char *name, std::uint32_t size = 256u) {
    const std::int32_t uid = rt.memory().alloc_memblock(name, vitarecomp::MemBlockType::UserRw, size);
    return rt.memory().find_memblock(uid)->base;
}

constexpr std::uint32_t ngs_system_bytes = 1024u;
} // namespace

void register_sce_audio_av(vitarecomp::Runtime &runtime, std::shared_ptr<GuestThreads> threads) {
    auto mixer = std::make_shared<Mixer>();
    auto ports = std::make_shared<std::unordered_map<unsigned, Port>>();
    runtime.register_hle("SceAudio", 0x5BC341E4u, [ports](auto &rt, auto &ctx) {
        const auto frames = ctx.gpr[1], rate = ctx.gpr[2], mode = ctx.gpr[3];
        if (!frames || frames > 65536 || rate < 8000 || rate > 192000 || mode > 1) {
            ctx.gpr[0] = UINT32_MAX;
            return;
        }
        unsigned id = 1;
        while (ports->contains(id)) ++id;
        auto &port = (*ports)[id];
        port.frames = frames;
        port.rate = rate;
        port.channels = mode + 1;
        port.open(rt);
        ctx.gpr[0] = id;
    });
    runtime.register_hle("SceAudio", 0x69E2E6B5u, [ports](auto &, auto &ctx) {
        ctx.gpr[0] = ports->erase(ctx.gpr[0]) ? 0u : UINT32_MAX;
    });
    runtime.register_hle("SceAudio", 0x02DB3F5Fu, [ports, threads](auto &rt, auto &ctx) {
        const auto it = ports->find(ctx.gpr[0]);
        const auto data = ctx.gpr[1];
        if (it == ports->end() || (data && !rt.memory().is_mapped(data, it->second.samples.size() * 2))) {
            ctx.gpr[0] = UINT32_MAX;
            return;
        }
        const auto delay = it->second.submit(rt, data);
        if (threads && delay) delay_guest_thread(*threads, delay);
        ctx.gpr[0] = 0;
    });
    runtime.register_hle("SceAudio", 0x64167F11u, [ports](auto &rt, auto &ctx) {
        const auto it = ports->find(ctx.gpr[0]);
        const auto mask = ctx.gpr[1], ptr = ctx.gpr[2];
        if (it == ports->end() || !ptr || !rt.memory().is_mapped(ptr, 8)) {
            ctx.gpr[0] = UINT32_MAX;
            return;
        }
        for (unsigned c = 0; c < 2; ++c)
            if (mask & (1u << c))
                it->second.gain[c] = std::clamp(static_cast<int>(rt.memory().read32(ptr + c * 4)), 0, 32768);
        ctx.gpr[0] = 0;
    });
    runtime.register_hle("SceAudio", 0x12FB1767u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        // The game owns the foreground output, including its BGM profile.
        ctx.gpr[0] = ctx.gpr[0] <= 2 ? 1u : UINT32_MAX;
    });

    // SceNgs (Audio synthesis / ATRAC9 voice system)
    runtime.register_hle("SceNgs", 0x6CE8B36Fu, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        // sceNgsSystemGetRequiredMemorySize(params, *size)
        if (ctx.gpr[1] != 0u && rt.memory().is_mapped(ctx.gpr[1], 4u)) {
            rt.memory().write32(ctx.gpr[1], ngs_system_bytes);
        }
        ctx.gpr[0] = 0u;
    });
    runtime.register_hle("SceNgs", 0xED14CF4Au, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        // sceNgsSystemInit(mem, size, params, *handle)
        const auto workspace = ctx.gpr[0], size = ctx.gpr[1], output = ctx.gpr[3];
        if (!workspace || size < ngs_system_bytes || !rt.memory().is_mapped(workspace, ngs_system_bytes)
            || !output || !rt.memory().is_mapped(output, 4u)) {
            ctx.gpr[0] = 0xFFFFFFFFu;
            return;
        }
        rt.memory().write32(output, workspace);
        ctx.gpr[0] = 0u;
    });
    runtime.register_hle("SceNgs", 0x4A25BEBCu, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        ctx.gpr[0] = 0u; // sceNgsSystemRelease
    });
    runtime.register_hle("SceNgs", 0x684F080Cu, [mixer](auto &rt, auto &ctx) {
        mixer->system = ctx.gpr[0];
        mixer->update(rt, ctx);
        ctx.gpr[0] = 0u; // sceNgsSystemUpdate
    });
    runtime.register_hle("SceNgs", 0x477318C0u, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        // sceNgsRackGetRequiredMemorySize(sys, rackDesc, *size)
        if (ctx.gpr[2] != 0u && rt.memory().is_mapped(ctx.gpr[2], 4u)) {
            rt.memory().write32(ctx.gpr[2], 64u * 1024u);
        }
        ctx.gpr[0] = 0u;
    });
    runtime.register_hle("SceNgs", 0x0A92E4ECu, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        // sceNgsRackInit(sys, buf, rackDesc, *rackHandle)
        if (ctx.gpr[3] != 0u && rt.memory().is_mapped(ctx.gpr[3], 4u)) {
            rt.memory().write32(ctx.gpr[3], alloc_ngs_handle(rt, "SceNgsRack", 1024u));
        }
        ctx.gpr[0] = 0u;
    });
    runtime.register_hle("SceNgs", 0xDD5CA10Bu, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        ctx.gpr[0] = 0u; // sceNgsRackRelease
    });
    runtime.register_hle("SceNgs", 0xFE1A98E9u, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        // sceNgsRackGetVoiceHandle(rack, idx, *voiceHandle)
        if (ctx.gpr[2] != 0u && rt.memory().is_mapped(ctx.gpr[2], 4u)) {
            rt.memory().write32(ctx.gpr[2], alloc_ngs_handle(rt, "SceNgsVoice", 512u));
        }
        ctx.gpr[0] = 0u;
    });

    auto definition = std::make_shared<std::uint32_t>(0);
    auto voice_def_fn = [definition](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        if (!*definition) *definition = alloc_ngs_handle(rt, "SceNgsVoiceDef");
        ctx.gpr[0] = *definition;
    };
    runtime.register_hle("SceNgs", 0xE9B572B7u, voice_def_fn); // sceNgsVoiceDefGetTemplate1
    runtime.register_hle("SceNgs", 0x14EF65A0u, voice_def_fn); // sceNgsVoiceDefGetAtrac9Voice
    runtime.register_hle("SceNgs", 0x79A121D1u, voice_def_fn); // sceNgsVoiceDefGetMasterBuss
    runtime.register_hle("SceNgs", 0x9DCF50F5u, voice_def_fn); // sceNgsVoiceDefGetReverbBuss
    runtime.register_hle("SceNgs", 0x4D705E3Eu, voice_def_fn); // sceNgsVoiceDefGetDelayBuss
    runtime.register_hle("SceNgs", 0xAAD90DEBu, voice_def_fn); // sceNgsVoiceDefGetDistortionBuss


    auto parameter_buffers = std::make_shared<std::unordered_map<std::uint64_t, std::uint32_t>>();
    runtime.register_hle("SceNgs", 0xAB6BEF8Fu, [parameter_buffers](auto &rt, auto &ctx) {
        const auto out = ctx.gpr[3];
        if (!out || !rt.memory().is_mapped(out, 8u)) {
            ctx.gpr[0] = 0xFFFFFFFFu;
            return;
        }
        const auto key = (std::uint64_t{ctx.gpr[0]} << 32u) | ctx.gpr[1];
        auto &buffer = (*parameter_buffers)[key];
        constexpr std::uint32_t size = 4096u;
        if (!buffer) buffer = alloc_ngs_handle(rt, "SceNgsParamBuf", size);
        rt.memory().write32(out, buffer);
        rt.memory().write32(out + 4u, size);
        ctx.gpr[0] = 0;
    });
    runtime.register_hle("SceNgs", 0x3D46D8A7u, [parameter_buffers, mixer](auto &, auto &ctx) {
        const auto key = (std::uint64_t{ctx.gpr[0]} << 32u) | ctx.gpr[1];
        if (!ctx.gpr[1] && parameter_buffers->contains(key))
            mixer->voices[ctx.gpr[0]].params = parameter_buffers->at(key);
        ctx.gpr[0] = 0;
    });
    runtime.register_hle("SceNgs", 0xFA0A0F34u, [mixer](auto &rt, auto &ctx) {
        auto &v = mixer->voices[ctx.gpr[0]];
        v.active = true;
        v.paused = false;
        v.offset = v.index = v.generated = v.consumed = v.skip_frames = 0;
        v.fraction = 0;
        if (v.params && (rt.memory().read32(v.params) & 0xffff) == 0x5ce6) {
            if (audio_stats) ++mixer->starts;
            v.offset = rt.memory().read32(v.params + 72);
            v.index = rt.memory().read8(v.params + 81);
        }
        if (trace_audio)
            std::fprintf(stderr,"[AUDIO] play=%x param=%x cb=%x user=%x\n",ctx.gpr[0],v.params,v.callback,v.userdata);
        ctx.gpr[0] = 0;
    });
    runtime.register_hle("SceNgs", 0xD7786E99u, [mixer](auto &, auto &ctx) {
        mixer->voices[ctx.gpr[0]].paused = true;
        ctx.gpr[0] = 0;
    });
    runtime.register_hle("SceNgs", 0x54CFB981u, [mixer](auto &, auto &ctx) {
        mixer->voices[ctx.gpr[0]].paused = false;
        ctx.gpr[0] = 0;
    });
    auto stop_voice = [mixer](auto &, auto &ctx) {
        mixer->voices[ctx.gpr[0]].active = false;
        ctx.gpr[0] = 0;
    };
    runtime.register_hle("SceNgs", 0x0E291AADu, stop_voice);
    runtime.register_hle("SceNgs", 0xBB13373Du, stop_voice);
    runtime.register_hle("SceNgs", 0xD668B49Cu, [mixer](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        // sceNgsPatchCreateRouting(patchInfo, *patchHandle)
        auto &mem = rt.memory();
        const auto out = ctx.gpr[1];
        ctx.gpr[0] = UINT32_MAX;
        if (!out || !mem.is_mapped(out, 4u)) return;
        const auto uid = mem.alloc_memblock("SceNgsPatch", vitarecomp::MemBlockType::UserRw, 128u);
        const auto handle = mem.find_memblock(uid)->base;
        mem.write32(out, handle);
        mixer->patch_blocks[handle] = uid;
        ++mixer->patch_creates;
        ctx.gpr[0] = 0u;
    });
    runtime.register_hle("SceNgs", 0x5551410Du, [mixer](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        // sceNgsVoiceGetInfo(voiceHandle, outInfo)
        const std::uint32_t out = ctx.gpr[1];
        if (out != 0u && rt.memory().is_mapped(out, 24u)) {
            for (std::uint32_t off = 0u; off < 24u; off += 4u) {
                rt.memory().write32(out + off, 0u);
            }
            const std::uint32_t state = mixer->voices[ctx.gpr[0]].active ? 1u : 0u;
            rt.memory().write32(out, state);
        }
        ctx.gpr[0] = 0u;
    });
    runtime.register_hle("SceNgs", 0x24E909A8u, [mixer](auto &, auto &ctx) {
        if (!ctx.gpr[1]) {
            auto &v = mixer->voices[ctx.gpr[0]];
            v.callback = ctx.gpr[2];
            v.userdata = ctx.gpr[3];
        }
        ctx.gpr[0] = 0u; // sceNgsVoiceSetModuleCallback
    });
    // Missing SceNgs handlers for stubbed imports
    runtime.register_hle("SceNgs", 0x98703DBCu, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        // sceNgsPatchGetInfo(patch, info)
        ctx.gpr[0] = 0u;
    });
    runtime.register_hle("SceNgs", 0xA0F5402Du, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        // sceNgsVoicePatchSetVolumesMatrix(voice, patch, matrix)
        ctx.gpr[0] = 0u;
    });
    runtime.register_hle("SceNgs", 0x9AB87E71u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        // sceNgsVoiceBypassModule(voice, module, bypass)
        ctx.gpr[0] = 0u;
    });
    runtime.register_hle("SceNgs", 0xC9B8C0B4u, [mixer](auto &rt, auto &ctx) {
        const auto id = ctx.gpr[0], module = ctx.gpr[1], data = ctx.gpr[2], size = ctx.gpr[3];
        ctx.gpr[0] = UINT32_MAX;
        if (!data || !size || size > sizeof(PcmBlock) || !rt.memory().is_mapped(data, size)) return;
        if (module == 1 && size == sizeof(PcmBlock)) {
            rt.memory().write_bytes(data, {reinterpret_cast<const std::uint8_t *>(mixer->master.data()), size});
        } else if (module == 0 && size == 24 && mixer->voices.contains(id)) {
            const auto &v = mixer->voices.at(id);
            const unsigned fields[]{v.offset, v.index, v.generated, v.consumed, v.generated, v.consumed};
            for (unsigned i = 0; i < 6; ++i) rt.memory().write32(data + i * 4, fields[i]);
        } else rt.memory().zero_bytes(data, size);
        ctx.gpr[0] = 0;
    });
    runtime.register_hle("SceNgs", 0xD0C9AE5Au, [mixer](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        // Routes are recreated during playback. Only release blocks allocated
        // for this mixer, by UID so a reused guest address is never freed.
        const auto block = mixer->patch_blocks.find(ctx.gpr[0]);
        if (block != mixer->patch_blocks.end()) {
            if (rt.memory().free_memblock(block->second)) ++mixer->patch_releases;
            mixer->patch_blocks.erase(block);
        }
        ctx.gpr[0] = 0u;
    });
}

} // namespace vitahle
