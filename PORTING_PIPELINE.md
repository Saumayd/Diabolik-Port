# Vita-to-PC porting pipeline

Use this guide for another ARMv7/Thumb-2 Vita title on this C++20 Windows host. It records the workflow used for Limited V and adds repeatable checks for the next project. A different console or engine needs its own loader, ABI and renderer assumptions.

**Start at the first stage without evidence.** A successful build proves compilation. A playable checkpoint requires a visible guest scene, accepted input, a resulting change and a successful restore after restart.

**Quick path** — Identify input → analyze → generate → configure → compile → boot → render → play → save and reload → verify clean build.

Jump to [stage checks](#2-follow-the-stages-in-order), [commands](#3-run-the-tools-safely), [failure catalogue](#failure-catalogue-from-limited-v) or the [checkpoint template](#copy-this-checkpoint-into-the-projects-agentsmd).

## 1. Set up the target

Run commands from the repository root in PowerShell. Use a local, loadable ELF or FSELF and the matching application files. Keep game files, generated game code, saves and captures local.

| Decision | Record before starting |
|---|---|
| Identity | Target folder, title ID, edition, region, executable SHA-256, patch version |
| Loader | ELF machine, load base, effective entry including ARM/Thumb mode, relocation results |
| Files | Application, patch, save and isolated test-save directories, required archives |
| Host | Compiler, CMake target, generated directory, display dimensions, optional media dependencies |
| First test | Expected boot screen, confirm/cancel buttons, first controllable scene, first save point |

Use `targets/more_blood` as a **structure example**. Its current launcher initializes a scaffold. Build the new runner around the load, registration and dispatch flow in `targets/limited_v/src/main.cpp`. Add its branch in `targets/CMakeLists.txt`, a matching executable and generated manifest in the target CMake file, and a separate `config/game.toml`. Compare the runner against that file. Current launchers set paths in C++.

Keep generic fixes in `src/` or `hle/src/`. Keep title behavior in the target or explicitly select it by title ID. Start a new title without addresses, forced state changes, offsets, asset dimensions or movie timing copied from Limited V.

## 2. Follow the stages in order

| Stage | Work and owning files | Evidence required to advance |
|---|---|---|
| A · Input | Check the target profile, local executable and save isolation. Start with the base game, then test patches separately. | Record a hash, confirm paths and establish a clean starting save. |
| B · Analysis | Run `vita_analyze`. Inspect JSON, import and function CSVs and the placeholder header. Review relocations, indirect branches, truncated functions, unsupported instructions and variable imports. | Entry resolves in the correct instruction mode. Explain relocation failures. Identify the imports the boot path actually reaches. |
| C · Recompilation | Run `vita_recomp` with the same binary and load base. Inspect `recomp_manifest.cmake`, `recomp_register.cpp` and translation units. Build with Ninja. | Registry and manifest agree with analysis. Verify the launcher calls generated registration and dispatches the entry. A scaffold can compile without any guest code. |
| D · Boot and host services | Trace the first guest call through `src/runtime.cpp`, `src/guest_memory.cpp`, `src/vita_elf.cpp` and `hle/src/sce_kernel.cpp`. Implement the smallest accurate import contracts. | Real worker callbacks run with valid arguments, stacks and TLS. A known file opens, returns expected bytes and closes. |
| E · First pixels | Trace a guest GXM draw through offscreen surface, composite, display descriptor and SDL presentation. Record texture, stride, indices, transforms, UVs and blend state. | Inspect a recognizable screen. Verify pitch padding and transparency. Record resolution, pixel count and hash for comparison. |
| F · Media and title | Trace media input, demux, decode, presentation, EOF, sound shutdown, close callback and the next resource request. Skip this stage's movie checks when the target has none. | Each real clip finishes once. A normal-rate run reaches a stable interactive title or first playable scene. |
| G · Play | Map guest buttons through the real input service. Exercise confirmation, cancellation, movement, transitions, dialogue and one branch. Compare before and after each input. | A new game reaches a controllable scene. A choice changes the subsequent scene or text. Verify real focus and physical controls separately. |
| H · Persistence | Use a disposable save root. Save two distinct scenes, decline an overwrite, restart the process, load each slot and advance. | Slot metadata, scene, text and branch match. Original saves remain unchanged. Test partial write failure and missing data. |
| I · Compatibility | Test a second route, scene fades, audio, fullscreen, resizing and a longer session. Profile CPU, GPU, frame times, audio queue starvation and live versus reserved memory. | List exactly which routes and devices passed. Compare performance with the same scene, timing and inputs. Keep a software fallback. |
| J · Clean verification | Remove probes, scripted keys, time multipliers and skipped draws. Rebuild the same directory and rerun tests. Replay the critical path at normal speed. | Record build, tests, first and last verified scenes, test conditions and outstanding exceptions in `AGENTS.md`. Mark incomplete checks pending. |

## 3. Run the tools safely

### Existing Limited V checkout

The checker uses Python 3.11+ and reads local files only. It never launches the game, configures CMake or regenerates code.

```powershell
$env:Path = 'C:\msys64\ucrt64\bin;' + $env:Path
python tools/check_port.py limited_v --through input
python tools/check_port.py limited_v --through analysis
python tools/check_port.py limited_v --through generated
python tools/check_port.py limited_v --through configured
python tools/check_port.py limited_v --through build
```

Use `--sha256 <known-hash>` to reject another executable revision. Use `--eboot`, `--report` and `--generated` for nondefault paths. These affect only the checker. A matching address list cannot establish binary provenance or prove that object files are current. Record the hash at analysis and generation time.

```powershell
python tools/check_port.py limited_v --through configured
if ($LASTEXITCODE) { throw 'Review the input, generated files and CMake cache' }
cmake --build build --target diabolik_limited_v vitarecomp_tests -j1
if ($LASTEXITCODE) { throw 'Build failed' }
ctest --test-dir build --output-on-failure
if ($LASTEXITCODE) { throw 'Tests failed' }
```

Close only your own running instance before relinking. Reuse `build`, compile with one job and avoid a second generated tree unless comparing a regeneration. If a public header changes, confirm dependent objects rebuilt. Check dependency tracking and rebuild affected objects when stale.

### New target only

Example variable names below use the existing second scaffold. Substitute the actual target and verified load base. Stop at the first failure. The More,Blood scaffold alone cannot run a game.

```powershell
$target = 'more_blood'
$title = 'PCSG00509'
$base = '0x81000000'
$inputFile = "data/$target/app0/eboot.bin"
$report = "analysis/$($title.ToLowerInvariant())_report.json"
$generated = "targets/$target/generated"
python tools/check_port.py $target --through scaffold
if ($LASTEXITCODE) { throw 'Fix scaffold' }
python tools/check_port.py $target --through input --eboot $inputFile
if ($LASTEXITCODE) { throw 'Check game input' }
cmake --build build --target vita_analyze vita_recomp -j1
if ($LASTEXITCODE) { throw 'Build tools failed' }
$env:VITARECOMP_NIDS_CSV = (Resolve-Path configs/vita_nids.csv).Path
$stem = $report -replace '\.json$', ''
foreach ($suffix in '.json', '_imports.csv', '_functions_auto.csv', '_hle_stubs.hpp') {
    if (Test-Path -LiteralPath ($stem + $suffix)) { throw 'Preserve the previous analysis first' }
}
.\build\vita_analyze.exe $inputFile $report $base
if ($LASTEXITCODE) { throw 'Analysis failed' }
python tools/check_port.py $target --through analysis --report $report --eboot $inputFile
if ($LASTEXITCODE) { throw 'Review report' }
```

Read the report before generating. The placeholder header lists discoveries. Implement the called functions and imported variables in the appropriate HLE modules. Preserve any existing report sidecars and hand-edited units.

```powershell
if (Test-Path $generated) { throw 'Review the existing translation units before regeneration' }
.\build\vita_recomp.exe $inputFile $generated --load-base $base --max-insns-per-unit 4000
if ($LASTEXITCODE) { throw 'Generation failed' }
python tools/check_port.py $target --through generated --eboot $inputFile
if ($LASTEXITCODE) { throw 'Check generated registration' }
```

CMake selects **one** game per build. For a new checkout, configure once with `cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DVITARECOMP_TARGET=$target` before building tools. Reconfigure after generation so CMake reads the manifest. In an existing checkout, finish the current target's work first. When intentionally switching, use `cmake -S . -B build -DVITARECOMP_TARGET=$target`, then build the executable named by the scaffold check plus `vitarecomp_tests` with `-j1`. The default unit size above is a starting point. Keep the generation parameters with the input hash.

### Background smoke test

The Limited V runner writes system data even when headless. Use a fresh temporary directory in a separate PowerShell session. The save override applies only with `--headless`.

```powershell
$trial = New-Item -ItemType Directory -Path (Join-Path $env:TEMP ("vita-" + [guid]::NewGuid()))
if (!$trial) { throw 'Could not isolate test saves' }
$env:DIABOLIK_HEADLESS_SAVE_ROOT = $trial.FullName
$env:SDL_AUDIODRIVER = 'dummy'
$env:DIABOLIK_FAST = '1'
$shot = Join-Path $trial.FullName "frame.bmp"
.\build\targets\limited_v\diabolik_limited_v.exe --headless --exit-ms 30000 --dump-fb $shot
```

Thirty seconds is a smoke test. A timeout is only a sampling deadline. Inspect the image and the last guest activity. Remove your capture after checking it. Enable only the trace needed in the test process. Unset diagnostic variables after the run because several flags test for presence even when set to zero.

| Variable | Diagnostic use |
|---|---|
| `DIABOLIK_TRACE` | Import calls, first missing contract |
| `DIABOLIK_GXM_TRACE` | Draw state, textures, surfaces and scanout |
| `DIABOLIK_MOVIE_TRACE` | Clip identity, wrapper state, clock and close |
| `DIABOLIK_AUDIO_TRACE` with `SDL_AUDIODRIVER=dummy` | Silent PCM and queue checks. Listening requires a real device. |
| `DIABOLIK_FAST` | Shorter guest waits. Recheck timing-sensitive failures at normal speed. |
| `DIABOLIK_GPU_GXM` | Optional SDL video conversion. Identify the selected backend and measure before claiming a speedup. |

Temporary automated keyboard injection, accelerated movie clocks and skipped draws used during development are absent from the clean runner.

## 4. Diagnose the first broken step

Capture one success and one failure using the same build and scene. Compare **producer → data → consumer → acknowledgement → next state**. Record the guest thread, PC, LR, object identity, previous and next state, expected return, actual return and relevant byte counts. Change one thing and repeat both cases. If a workaround changes the symptom without restoring the expected transition, remove it.

### Black screen decision tree

1. **Did the guest stop?** Inspect the failing thread's last call, instruction and stack. The display thread can have an unrelated PC.
2. **Is the requested scene active?** If no, check the previous scene's close callback, queued work, allocator result and resource-ready flags.
3. **Did the game submit draws beyond clears?** If no, check scene state and asset availability. If yes, compare vertices, texture contents and the pixel immediately before and after each pass.
4. **Does the offscreen image look right?** If yes, check the final copy, pitch, color order and late overlays. If no, inspect sampler coordinates, shader inputs, texture layout and blending.
5. **Does a fresh load of the same scene work?** If yes, compare transition state and retained draw commands. Test with continuous draws. A shortcut that omits a required earlier render can create its own black frame.

### Failure catalogue from Limited V

The middle column gives a reusable test. The right column records the actual intervention. Transfer the diagnosis only when the evidence matches.

| Symptom | Check first | What worked here |
|---|---|---|
| First callback crashes | Compare thread creation and start, copied arguments, SP and TLS. | Created dormant threads and assigned separate stacks and TLS. Fixed successful module loads to return zero. |
| Files exist but resource setup fails | Inspect imported variables as well as callable NIDs. Check guest ABI, paths, return codes and alignment. | Bound the libc character table and stack guard. Honored requested CDRAM alignment. |
| Missing indirect call or impossible pointer | Identify the first corrupt write. Compare original instruction bytes, register effects and next PC. | Fixed Thumb PLD misread as LDRB into PC. Corrected NEON VLD2/VST2 writeback that corrupted the HCA decoder. |
| Strange regression after changing runtime layout | Compare object dependencies with the changed headers. | Recompiled three stale generated objects that still read an obsolete stop-flag offset. |
| Empty movie or repeated logos | Match archive offsets and clip IDs to player objects. Count submitted, decoded and presented frames separately. | Enabled FFmpeg AVC output, handled packed NV12 and synchronized presentation with the player clock. Wrapper reuse alone did not prove a loop. |
| Video stalls after 21 frames | Track the oldest staged packet and free descriptors through every borrower and return queue. | Silent audio packets blocked staging. Used the guest's unused-stream return path. All 214 IF frames reached real EOF. |
| Opening finishes but title never starts | Compare short and long clips at EOF, sound key-off, post-roll and close. | Retired voices on key-off. A title-specific silent-playback branch allowed close after genuine EOF. |
| Loader stays busy or labels never appear | Log failed allocations during archive reads **and** secondary image copies. Check release ownership. | Bounded 1 KiB-aligned libc fallback in the paired allocator. Pool exhaustion remains unexplained. |
| Distorted or missing textures | Verify primitive type, index order, row pitch, format, palette at draw time and block ordering. | Fixed strip/fan handling and added P8 palette and swizzled BC1 sampling. Confirmed rain with matched captures. |
| Visible buttons respond but their text is absent | Compare source UV span with screen size and atlas bounds before and after moving the cursor. | The chapter menu sampled a one-texel span. Recovered native-size rectangles on this title's 1024×872 atlas only. |
| Dialogue runs behind black | Compare direct entry against a loaded checkpoint and sample the final compositing pass. | Scoped a repeated 254/255 black overlay workaround to chapter entry and resumed dialogue. The underlying guest cause is open. |
| Input disappears or acts twice | Check focus, press/release between polls and dialog ownership. | Buffered short taps, cleared pending input on focus loss and routed active dialog input away from the guest. |
| Saves disappear or show only a name | Check metadata, slot IDs, continuation lists and restoration in another process. | Preserved IDs across empty continuation lists, refreshed occupancy and read multiline previews. Data and metadata still use separate file replacements. |
| Silence or stutter | Measure decoded PCM, nonzero mixed samples, queued frames, underruns and refill callbacks. | Fixed decoder writeback and mixed PCM into a bounded SDL queue. A 500 μs diagnostic display wait caused a crash and was reverted. |

## 5. Keep fixes reproducible

- **Shared code** — Fix instruction semantics in the decoder or emitter and add a tiny regression test. Test HLE calls through imports with valid and invalid guest buffers. Prefer deterministic pixel checks for texture decoding.
- **Generated code** — Before regeneration, inventory manual fixes by guest address and purpose. Preserve them as tested changes or move them upstream. An input change can move every unit boundary. Never infer safety from an unchanged filename.
- **Title exceptions** — Record the evidence, activation condition, scope, regression test and removal condition. Preserve the Limited V startup workarounds, movie routing and close changes, resource fallback, PCM clamps, resource lock, PLD correction, chapter fade and atlas fixes when working on that title. New games start without these exceptions.
- **Performance** — Keep the same scene, renderer, machine, input cadence and save for comparisons. Measure frame time, audio dropouts and memory after repeated transitions. A larger free list alone does not establish a leak.
- **Evidence** — Keep test data and detailed notes local. Remove temporary outputs after verifying the result.

### Copy this checkpoint into the project's AGENTS.md

```text
Target / edition / binary SHA-256 / patch version
Build directory / compiler / load base / generator options
Stage and verdict (passed, partial, blocked, untested)
Last verified scene and exact input sequence
First failed transition and expected result
Observed thread, PC/LR, state, return value and counters
Changed files and regression test
Title-only workaround, scope and removal condition
Verification conditions (normal or accelerated, headless or focused, audio device)
Save isolation, cleanup and original save integrity
Next single experiment and what result would settle it
```

### Reference checkpoint

Limited V reached Ayato's Dark No. 01, its first choice and a successful save/reload in Ayato's room. The chapter panel and cursor were separately verified before and after unlocking 01. This establishes a playable checkpoint. Physical keyboard focus, speaker quality, other routes, later fades and full-game completion still need their own evidence.
