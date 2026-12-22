# Diabolik Port 0.1.0 — Windows host developer preview

This source release is for developers working on the Windows host and its tools. It includes the C++20 runtime, Vita service implementations, Direct3D 11 and software renderers, an analyzer, a recompiler and synthetic tests.

**There is no playable game in this download.** The host builds without game data. Running Limited V requires a separate game installation, a matching set of locally generated guest units and game-specific corrections. The original game files alone are insufficient. This package excludes game assets, generated units, translation archives, save data and executables.

## Try the preview

1. Download `Diabolik-Port-0.1.0-source.zip` and its `.sha256` file to the same directory.
2. In MSYS2 UCRT64, run `sha256sum --check Diabolik-Port-0.1.0-source.zip.sha256` and check for `OK`.
3. Extract the ZIP. Follow `BUILDING.md` in the extracted directory to build the tools and run CTest.

## What has been tested

- A separately prepared Limited V installation reached Ayato’s Ending 01. Restarting restored an ending save. Completing the ending unlocked Special, which persisted after restarting. The Heaven Prologue, event gallery and ending movie opened.
- The host supports direct video texture sampling, GPU-resident framebuffers, English name entry with the matching local integration, and chapter previews in the save dialog.
- Automated tests cover rendering, audio mixing, controller input, save handling and memory access. Windows CI builds the standalone host from the packaged source.

## Limits

Testing used hidden windows, simulated input and dummy audio. Other routes and endings, physical controllers, speaker output, movie synchronization and performance across GPUs remain incompletely tested. Some graphics and prompts are still in Japanese. More,Blood is a project scaffold.

The original host code, tools and documentation are available under the MIT License. See `LICENSE` in the ZIP. This independent project includes no game content or rights to third-party material.
