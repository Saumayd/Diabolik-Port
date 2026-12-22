# Diabolik Port

Diabolik Port is an experimental Windows project for running **Diabolik Lovers Limited V Edition** (PS Vita, PCSG00272). A C++20 host runs recompiled ARMv7 code, renders the game's graphics, and maps keyboard input to Vita controls.

**[0.1.0 developer preview](RELEASE.md)** · **[Build the host](BUILDING.md)** · **[Player guide](PLAYING.md)**

**This is a source release for developers.** Build the host, analysis tools and tests without a game installation. To play Limited V, the launcher also needs a local game installation and corrected guest code from a separately prepared build. The repository excludes game content, generated guest code, saves and binaries.

## Getting started

1. Follow [Building the Windows host](BUILDING.md) in MSYS2 UCRT64.
2. Run CTest to check the standalone runtime with synthetic fixtures.
3. See the [porting pipeline](PORTING_PIPELINE.md) for target preparation and known limitations.

The [player guide](PLAYING.md) applies to prepared local installations. More,Blood currently has a target scaffold only.

## What works in the local build

| Area | Verified progress |
| --- | --- |
| Story | Ayato’s Dark, Maniac and Ecstasy chapters through Ending 01, Kanato’s Dark Prologue and the Special menu |
| English UI | Speaker names, typed and on-screen name entry, selected prompts and keyboard hints with the matching English script and guest integration |
| Saves | Chapter and dialogue previews, overwrite cancellation, and restoring Ecstasy and Ending 01 saves after restarting |
| Graphics | Native Direct3D 11 presentation, GPU-resident framebuffers, Status meters and a software fallback |
| Movies | Hardware H.264 decoding with direct sampling of supported decoder textures and playback of the ending movie |
| Audio | Guest PCM mixing into an SDL audio queue, with game-only mute and volume controls |

On supported Windows systems, the renderer keeps full-size frames on the GPU until the guest needs their pixels. See the [player guide](PLAYING.md) for compatibility settings. Press **F1** for controls or **F3** for the guest frame submission rate.

## License

The original host code, tools and documentation are available under the [MIT License](LICENSE). Third-party libraries, including SDL2 and FFmpeg, retain their own licenses. This project is independent of the game developers and publishers. The license grants no rights to the original game, its assets or third-party translations.

## Reporting problems

Include the target, scene, last successful action, renderer and a short description of what changed. Remove local paths and personal details. Keep game data, saves, generated source and dumps out of public reports.

## Testing limits

Automated runs use a hidden window, isolated saves and dummy audio. Keyboard and gamepad mappings have automated coverage. Physical controller behavior, speaker output, exact movie synchronization and full-route compatibility still need hands-on testing.
