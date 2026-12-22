# Building the Windows host

The default build compiles the C++20 runtime, Vita service implementations, analyzer, recompiler and tests. The tests use synthetic data and temporary save slots. No game installation is needed.

## Set up MSYS2

Use a 64-bit **UCRT64** terminal. Install the compiler, build tools, SDL2, FFmpeg and Python 3.11 or newer.

```bash
pacman -S --needed mingw-w64-ucrt-x86_64-{gcc,cmake,ninja,SDL2,ffmpeg,python}
```

## Build and test

Run these commands at the repository root. Use a fresh checkout for this configuration. If you already have a configured game build, keep its CMake cache and run just the build and test commands.

```bash
python tools/check_port.py limited_v --through scaffold
python tools/check_port.py more_blood --through scaffold
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_REQUIRE_FIND_PACKAGE_SDL2=ON
cmake --build build --target vitarecomp_tests -j1
SDL_AUDIODRIVER=dummy DIABOLIK_GPU_GXM=0 ctest --test-dir build --output-on-failure
```

The test target builds both CLI tools. The analyzer uses a built-in set of import names if an optional local NID table is absent. On a Direct3D 11 machine, repeat CTest with `DIABOLIK_GPU_GXM=1` to request hardware rendering. A passing test alone does not establish hardware use.

## Prepared game builds

The Limited V runner needs the matching local `targets/limited_v/generated/recomp_manifest.cmake`, registration code and translation units, including game-specific corrections. The standard recompiler alone cannot reproduce every local fix. Keep the original files and any generated output outside Git. The [porting pipeline](PORTING_PIPELINE.md) covers validation and known issues.

With that code already available, configure with `-DVITARECOMP_TARGET=limited_v` and build `diabolik_limited_v` and `vitarecomp_tests` with one job. The [player guide](PLAYING.md) covers the expected file locations and controls. More,Blood is a scaffold.

## Packaging a source preview

From a Git checkout, run `python tools/package_source.py out`. The script exports the committed HEAD, checks the tracked paths and writes a source ZIP and SHA-256 checksum. Local edits are excluded. Review the archive contents before distribution. CI extracts the ZIP and runs the standalone build and tests from that copy.

The prepared build's optional Tab editor relies on a local guest input hook and label refresh. Those generated units are excluded along with other guest-specific corrections. A stock regeneration does not provide the same gameplay coverage.

## Before sharing changes

Review `git diff --cached --stat` and `git diff --cached --check`. Include source, synthetic tests and documentation only. Keep local profiles, dumps, screenshots, save files and proprietary material out of commits and issue reports.
