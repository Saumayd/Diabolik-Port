# Diabolik Port

An experimental Windows x64 player for **Diabolik Lovers Limited V Edition** (PS Vita, PCSG00272). The player interprets ARM and Thumb instructions from your own compatible game installation at runtime.

**[Player guide](PLAYING.md)** · **[Release notes](RELEASE.md)** · **[Build from source](BUILDING.md)**

## Play on Windows

Extract the entire Windows player ZIP. Start `Diabolik Port.exe` and select your matching decrypted `eboot.bin`. The player uses the game in place and remembers its location. No compiler, SDK or MSYS2 installation is needed with the binary package.

The source ZIP is for developers. Neither package includes the game, a translation archive, saves or generated game code. More,Blood is a scaffold only.

## Tested configurations

The interpreter has reached the illustrated title, started a new game and saved and restored an Ayato Dark 02 scene after a restart. The older local development build had broader coverage, summarized below.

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

The original host code, tools and documentation are available under the [MIT License](LICENSE). Third-party libraries (including SDL2, MinGW runtime libraries, and optional FFmpeg) retain their own licenses; Windows builds default to native Windows Media Foundation for H.264 decoding. This project is independent of the game developers and publishers. The license grants no rights to the original game, its assets or third-party translations.

## Reporting problems

Include the target, scene, last successful action, renderer and a short description of what changed. Remove local paths and personal details. Keep game data, saves, generated source and dumps out of public reports.

## Testing limits

Automated runs use a hidden window, isolated saves and dummy audio. Keyboard and gamepad mappings have automated coverage. Physical controller behavior, speaker output, exact movie synchronization and full-route compatibility still need hands-on testing.
