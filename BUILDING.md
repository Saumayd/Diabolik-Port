# Building the Windows host

The default build compiles the C++20 runtime, Vita service implementations, analyzer, recompiler and tests. The tests use synthetic data and temporary save slots. No game installation is needed.

## Set up MSYS2

Use a 64-bit **UCRT64** terminal. Install the compiler, build tools, SDL2 and Python 3.11 or newer. FFmpeg is optional (`-DVITARECOMP_USE_WMF=OFF`); Windows builds default to native Windows Media Foundation for H.264 decoding.

```bash
pacman -S --needed mingw-w64-ucrt-x86_64-{gcc,cmake,ninja,SDL2,python}
```

## Build and test

Run these commands at the repository root. Use a fresh checkout for this configuration. If you already have a configured game build, keep its CMake cache and run just the build and test commands.

```bash
python tools/check_port.py limited_v --through scaffold
python tools/check_port.py more_blood --through scaffold
cmake -S . -B build -G Ninja -DVITARECOMP_TARGET=limited_v -DCMAKE_BUILD_TYPE=Release -DCMAKE_REQUIRE_FIND_PACKAGE_SDL2=ON
cmake --build build --target diabolik_limited_v_host vitarecomp_tests -j1
SDL_AUDIODRIVER=dummy DIABOLIK_GPU_GXM=0 ctest --test-dir build --output-on-failure
```

The test target builds both CLI tools. The analyzer uses a built-in set of import names if an optional local NID table is absent. On a Direct3D 11 machine, repeat CTest with `DIABOLIK_GPU_GXM=1` to request hardware rendering. A passing test alone does not establish hardware use.

## Windows player

The `diabolik_limited_v_host` target reads the user's executable at runtime. It builds without generated game units. Use `--portable` with the console build to test the file picker. The separate `diabolik_limited_v` target is for private development with precompiled guest units and must stay out of player packages.

## Package the Windows player

Run `python tools/package_windows.py` with Python 3.11 or later after building the host. Pass `--msys` with your MSYS2 root if different from `C:/msys64`. The script checks the unstripped host for interpreter symbols, rejects the compiled guest target, and detects whether the binary uses Windows Media Foundation (default: 4 runtime DLLs, `Diabolik-Port-Host-WMF-Windows-x64.zip`) or FFmpeg (`-DVITARECOMP_USE_WMF=OFF`: 83 runtime DLLs, `Diabolik-Port-Host-Windows-x64.zip`). It packages the existing executable and its runtime libraries without calling the compiler. Test your own local output with `python tools/package_windows.py --verify-only "path/to/PCSG00272" --output "build/release/Diabolik-Port-Host-WMF-Windows-x64.zip"`.

The runtime source index and supplemental notices under `tools/runtime_notices` match the UCRT64 packages used in this release candidate (WMF packages ship the 3-package subset: `SDL2`, `gcc`, `winpthreads`). Package versions change. Review and update those files before packaging a different runtime. Publish the matching host source and keep the corresponding sources for the runtime components available alongside any binary distribution. Review licensing before distribution.

## Packaging a source preview

From a Git checkout, run `python tools/package_source.py out`. The script exports the committed HEAD, checks the tracked paths and writes a source ZIP and SHA-256 checksum. Local edits are excluded. Review the archive contents before distribution. CI extracts the ZIP and runs the standalone build and tests from that copy.

The prepared build's optional Tab editor relies on a local guest input hook and label refresh. Those generated units are excluded along with other guest-specific corrections. A stock regeneration does not provide the same gameplay coverage.

## Before sharing changes

Review `git diff --cached --stat` and `git diff --cached --check`. Include source, synthetic tests and documentation only. Keep local profiles, dumps, screenshots, save files and proprietary material out of commits and issue reports.
