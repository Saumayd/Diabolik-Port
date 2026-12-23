"""Package the already linked local Limited V host-only player. Never builds or publishes it.

Fails closed against AOT runners that link compiled guest translation units.
Use the existing MSYS2 UCRT64 installation and matching pacman database.
"""
from concurrent.futures import ThreadPoolExecutor
from hashlib import sha256
from pathlib import Path
from tempfile import TemporaryDirectory
from zipfile import ZipFile, ZIP_DEFLATED
import argparse
import os
import re
import subprocess

ROOT = Path(__file__).resolve().parents[1]
RUNNER = ROOT / "build/targets/limited_v/diabolik_limited_v_host.exe"
EXPECTED_RUNNER_NAME = "diabolik_limited_v_host.exe"
MAX_HOST_TEXT_BYTES = 4 * 1024 * 1024
PLAYER = "Diabolik Port.exe"
OUTPUT = ROOT / "build/release/Diabolik-Port-Host-Windows-x64.zip"
LICENSE_FILE = ROOT / "LICENSE"

GUIDE = r"""Diabolik Port - Host-Only Windows x64 Player (Release Candidate)
============================================================

This is the host-only Windows x64 player for Diabolik Lovers: Limited V
Edition (PCSG00272). It executes your own supplied game files on the
host runtime and contains no compiled guest translation units, no game
assets, no translation archives, no saves, and no source code.

First-run setup
---------------
1. Extract the entire ZIP into an empty folder. Keep all bundled DLLs
   beside Diabolik Port.exe. No MSYS2 installation or compiler is needed.
2. Double-click Diabolik Port.exe and select your own matching decrypted
   eboot.bin. You can also drop eboot.bin or the PCSG00272 folder onto
   Diabolik Port.exe.
3. The player remembers the folder without copying your game. Hold Shift
   while starting to select a different game folder.

Required files for Limited V Edition (PCSG00272)
------------------------------------------------
  eboot.bin (matching decrypted executable)
  data/SYSTEM.cpk
  data/GAME.cpk
  data/MOVIE.cpk
  data/SOUND.cpk

Only the tested executable revision is supported. The archive checks look
at CPK headers and minimum file size; use complete, matching archives.
No translation archive is included.

Controls
--------
  C / Escape / left click     Confirm or advance
  V / Enter / right click     Cancel or go back
  Arrow keys / wheel          Navigate
  Space                       Start or System Menu
  X                           Backlog
  Q / E                       Shoulder buttons
  Tab (at Name Entry)         Direct text entry (when supported)
  F1                          Show controls overlay
  F3                          Show guest frame rate
  F8 / F9 / F10               Mute / quieter / louder
  F11                         Toggle fullscreen

Quick start: at PRESS START, press C and select Start with C. At NAME
ENTRY, press Space to keep the default name, Left to select Yes, then C.
Allow a few minutes for the intro and opening movie on first boot.

Saves and settings
------------------
  Paste %LOCALAPPDATA%\Diabolik Port\PCSG00272 into File Explorer.
  Saves live in savedata0 (back up the whole folder, including .slots,
  before replacing saves). Removing game-path.txt resets the file picker
  without touching your saves.

Troubleshooting environment variables
-------------------------------------
  DIABOLIK_GPU_GXM=0          Use software drawing/video decoding
  DIABOLIK_NATIVE_PRESENT=0   Use SDL texture upload path
  DIABOLIK_GPU_VIDEO=0        Use software H.264 decode with GPU draw
  DIABOLIK_ZERO_COPY=0        Disable direct sampling of video textures

Licensing and notices
---------------------
  LICENSE.txt                     MIT License for Diabolik Port host code
  Notices/Runtime libraries.txt   Bundled MSYS2 UCRT64 runtime DLLs
  Notices/Runtime sources.txt Versioned source archives

The host source is MIT licensed. This binary distribution includes GPL
components including FFmpeg. See Notices for the GPL, library licenses
and links to source packages. The game and translations are not included.
"""


def validate_host_runner(runner, bin_dir):
    """Fail closed if the runner is missing, stripped, or links compiled guest units."""
    if not runner.is_file():
        raise FileNotFoundError(f"Missing host-only runner: {runner}")
    if runner.name.lower() != EXPECTED_RUNNER_NAME:
        raise ValueError(
            f"Refusing runner {runner.name!r}: host-only packaging requires {EXPECTED_RUNNER_NAME}"
        )

    nm_out = subprocess.check_output(
        [bin_dir / "nm.exe", "--defined-only", runner],
        text=True,
        encoding="utf-8",
        errors="replace",
    )
    if not nm_out.strip():
        raise ValueError("Runner symbol table is empty or stripped; cannot verify absence of AOT code")
    aot_symbol = re.search(
        r"(?:vitarecomp_register_all|vitarecomp::generated|10vitarecomp9generated|\b_*sub_81[0-9a-fA-F]{6})",
        nm_out,
    )
    if aot_symbol:
        raise ValueError(f"Refusing AOT runner containing guest symbol: {aot_symbol.group(0)}")
    if "_ZN10vitarecomp7Runtime17dispatch_fallbackEjRNS_10ArmContextE" not in nm_out:
        raise ValueError("Runner lacks host fallback interpreter symbol (dispatch_fallback)")

    sections = subprocess.check_output([bin_dir / "objdump.exe", "-h", runner], text=True)
    text_sec = re.search(r"^\s*\d+\s+\.text\s+([0-9a-fA-F]+)", sections, re.M)
    if not text_sec:
        raise ValueError("Could not locate .text section in runner")
    text_size = int(text_sec.group(1), 16)
    if text_size > MAX_HOST_TEXT_BYTES:
        raise ValueError(
            f"Refusing oversized .text section ({text_size:,} bytes > {MAX_HOST_TEXT_BYTES:,}); "
            "looks like an AOT build"
        )

    binary = runner.read_bytes()
    if b"vitarecomp_register_all" in binary or b"gap_stub_fast" in binary or b"10vitarecomp9generated" in binary:
        raise ValueError("Refusing AOT runner markers found in binary")
    if re.search(rb"(?<!dbg_)sub_81[0-9A-Fa-f]{6}", binary):
        raise ValueError("Refusing runner containing compiled sub_81xxxxxx symbols")
    for required in (b"DIABOLIK_HEADLESS_SAVE_ROOT", b"--check-game", b"limited_v_resource_alloc_fallback"):
        if required not in binary:
            raise ValueError(f"Runner lacks required host-only player marker: {required.decode('ascii')}")


def dependencies(runner, bin_dir):
    """Resolve the executable's import closure, never the contents of PATH."""
    system = Path(os.environ["SystemRoot"]) / "System32"

    def imports(path):
        raw = subprocess.check_output([bin_dir / "objdump.exe", "-p", path])
        return re.findall(rb"^\s*DLL Name:\s*(\S+)", raw, re.M)

    found = {}
    queue = [runner]
    with ThreadPoolExecutor(max_workers=4) as pool:
        while queue:
            batch, queue = queue, []
            for names in pool.map(imports, batch):
                for entry in names:
                    name = entry.decode("ascii").lower()
                    if name in found or name.startswith(("api-ms-win-", "ext-ms-win-")):
                        continue
                    if not re.fullmatch(r"[\w+.-]+\.dll", name):
                        raise ValueError(name)
                    path = bin_dir / name
                    if not path.is_file():
                        if (system / name).is_file():
                            continue
                        raise FileNotFoundError(name)
                    found[name] = path
                    queue.append(path)
    has_avcodec = any(name.startswith("avcodec-") for name in found)
    has_wmf = False
    if not has_avcodec:
        raw_exe = subprocess.check_output([bin_dir / "objdump.exe", "-p", runner])
        has_wmf = b"mfplat.dll" in raw_exe.lower()
    if not {"sdl2.dll", "libstdc++-6.dll"} <= found.keys() or (not has_avcodec and not has_wmf):
        raise ValueError("Expected SDL2 with either FFmpeg or Windows Media Foundation")
    return found, has_wmf


def notices(msys, dlls, wmf=False):
    """Read installed packages' license files, metadata, and versioned source links."""
    owners = {}
    files = {}
    rows = []
    source_list = (ROOT / "tools/runtime_notices/sources.txt").read_text(encoding="utf-8")
    sources = {}
    for block in source_list.strip().split("\n\n")[1:]:
        key, libraries, url = block.splitlines()
        if not url.startswith("https://repo.msys2.org/mingw/sources/" + key + ".src.tar."):
            raise ValueError(f"Check source URL for {key}")
        sources[key] = set(libraries.split(", "))
    actual = {}
    for record in sorted((msys / "var/lib/pacman/local").glob("mingw-w64-ucrt-x86_64-*/files")):
        entries = record.read_text(encoding="utf-8").splitlines()
        names = sorted(p[11:].lower() for p in entries
                       if p.startswith("ucrt64/bin/") and p[11:].lower() in dlls)
        if not names:
            continue
        desc = record.with_name("desc").read_text(encoding="utf-8")
        fields = {key: val.strip().replace("\n", ", ") for key, val in
                  re.findall(r"%(\w+)%\n(.*?)(?:\n\n|\Z)", desc, re.S)}
        package = fields["NAME"]
        version = fields["VERSION"]
        lic_expr = fields.get("LICENSE", "")
        lic_entries = []
        for entry in entries:
            if not entry.startswith("ucrt64/share/licenses/") or entry.endswith("/"):
                continue
            source = (msys / entry).resolve()
            if not source.is_relative_to(msys / "ucrt64/share/licenses"):
                raise ValueError(entry)
            data = source.read_bytes()
            if b"\0" in data or len(data) > 1024 * 1024:
                raise ValueError(entry)
            rel = "Notices/" + entry.removeprefix("ucrt64/share/licenses/")
            files[rel] = data
            lic_entries.append(rel)
        key = fields["BASE"] + "-" + version.split(":")[-1]
        actual.setdefault(key, set()).update(names)
        if not lic_entries:
            extra = ROOT / "tools/runtime_notices" / (key + ".txt")
            if not extra.is_file():
                raise ValueError(f"Missing upstream notice for {key}")
            rel = "Notices/" + extra.name
            files[rel] = extra.read_bytes()
            lic_entries.append(rel)
        rows.append("\n".join([
            f"{package} {version}",
            fields.get("URL", ""),
            lic_expr,
            ", ".join(names),
            "License files: " + (", ".join(lic_entries) if lic_entries else "NONE IN UCRT64 SHARE/LICENSES"),
        ]))
        for name in names:
            owners[name] = package
    if dlls.keys() - owners.keys():
        raise ValueError("Unknown packages for " + str(dlls.keys() - owners.keys()))

    if not wmf and actual != sources:
        raise ValueError("DLL versions or file list changed. Update the source index and notices.")
    if wmf:
        subset_blocks = [source_list.strip().split("\n\n")[0]]
        for block in source_list.strip().split("\n\n")[1:]:
            lines = block.splitlines()
            key = lines[0]
            if key in actual:
                if not actual[key] <= set(lines[1].split(", ")):
                    raise ValueError(f"DLL list changed for {key}. Update sources.txt.")
                subset_blocks.append("\n".join([key, ", ".join(sorted(actual[key])), lines[2]]))
        if len(subset_blocks) - 1 != len(actual):
            raise ValueError("Missing source entry for WMF runtime DLLs in sources.txt")
        source_list = "\n\n".join(subset_blocks) + "\n"
    files["Notices/Runtime libraries.txt"] = ("\n\n".join(rows) + "\n").encode()
    files["Notices/Runtime sources.txt"] = source_list.encode()
    return files


def package(msys, runner, output):
    bin_dir = msys / "ucrt64/bin"
    validate_host_runner(runner, bin_dir)
    if not LICENSE_FILE.is_file():
        raise FileNotFoundError(f"Missing project license file: {LICENSE_FILE}")
    license_bytes = LICENSE_FILE.read_text(encoding="utf-8").replace("\r\n", "\n").replace("\n", "\r\n").encode("utf-8")

    dlls, is_wmf = dependencies(runner, bin_dir)
    notes = notices(msys, dlls, wmf=is_wmf)
    if output is None:
        output = ROOT / ("build/release/Diabolik-Port-Host-WMF-Windows-x64.zip" if is_wmf else OUTPUT.name)
    output.parent.mkdir(parents=True, exist_ok=True)
    with TemporaryDirectory(dir=output.parent) as tmp:
        exe = Path(tmp) / PLAYER
        # Change only the copy. Its GUI subsystem activates the file picker.
        subprocess.run([bin_dir / "objcopy.exe", "--strip-all", "--subsystem", "windows",
                        runner, exe], check=True)
        stripped = exe.read_bytes()
        for forbidden in (b"vitarecomp_register_all", b"gap_stub_fast", b":/Users/", b":\\Users\\", b"/home/"):
            if forbidden in stripped:
                raise ValueError(f"Unexpected marker in stripped executable: {forbidden!r}")
        del stripped

        archive = Path(tmp) / output.name
        files = {PLAYER: exe, **{p.name: p for p in dlls.values()}}
        guide_text = GUIDE
        if is_wmf:
            guide_text = guide_text.replace(
                "This binary distribution includes GPL\ncomponents including FFmpeg. See Notices for the GPL, library licenses\nand links to source packages.",
                "This build uses Windows Media Foundation for H.264 decoding and bundles\nonly SDL2 and MinGW runtime DLLs (no FFmpeg or codec DLLs). See Notices\nfor runtime library licenses and versioned source links.",
            )
        notes["Start here.txt"] = guide_text.replace("\r\n", "\n").replace("\n", "\r\n").encode("utf-8")
        notes["LICENSE.txt"] = license_bytes
        with ZipFile(archive, "w", ZIP_DEFLATED, compresslevel=7) as z:
            for name, path in sorted(files.items()):
                z.write(path, name)
            for name, data in sorted(notes.items()):
                z.writestr(name, data)
        with ZipFile(archive) as z:
            if set(z.namelist()) != set(files) | set(notes) or z.testzip():
                raise ValueError("ZIP verification failed")
        archive.replace(output)
    with output.open("rb") as f:
        h = sha256()
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    output.with_suffix(".zip.sha256").write_bytes(f"{h.hexdigest()}  {output.name}\n".encode())
    print(f"{output.name}  {output.stat().st_size:,} bytes, {len(dlls)} DLLs  {h.hexdigest()}")


def verify_local(game, output=None):
    """Smoke-test our local host-only ZIP on a clean PATH, without starting the game."""
    target = output or OUTPUT
    env = {k: v for k, v in os.environ.items() if not k.startswith(("DIABOLIK_", "SDL_"))}
    system = Path(os.environ["SystemRoot"])
    env["PATH"] = os.pathsep.join(map(str, [system / "System32", system]))
    expected = target.with_suffix(".zip.sha256").read_text().split()[0]
    if sha256(target.read_bytes()).hexdigest() != expected:
        raise ValueError("ZIP checksum mismatch")
    with TemporaryDirectory(dir=target.parent, prefix="Check host player ") as temp:
        base = Path(temp)
        folder = base / "player"
        folder.mkdir()
        isolated_appdata = base / "appdata"
        isolated_appdata.mkdir()
        env["LOCALAPPDATA"] = str(isolated_appdata)

        with ZipFile(target) as z:
            names = set(z.namelist())
            for req in (PLAYER, "Start here.txt", "LICENSE.txt",
                        "Notices/Runtime libraries.txt", "Notices/Runtime sources.txt"):
                if req not in names:
                    raise ValueError(f"Missing required archive entry: {req}")
            for name in names:
                if name in (PLAYER, "Start here.txt", "LICENSE.txt") or re.fullmatch(r"[\w+.-]+\.dll", name, re.I):
                    z.extract(name, folder)
                elif name.startswith("Notices/"):
                    z.extract(name, folder)
                else:
                    raise ValueError(f"Unexpected file {name}")

        exe_bytes = (folder / PLAYER).read_bytes()
        for forbidden in (b"vitarecomp_register_all", b"gap_stub_fast", b"10vitarecomp9generated"):
            if forbidden in exe_bytes:
                raise ValueError(f"Extracted executable contains AOT marker: {forbidden!r}")
        if re.search(rb"(?<!dbg_)sub_81[0-9A-Fa-f]{6}", exe_bytes):
            raise ValueError("Extracted executable contains compiled guest symbol strings")
        if b"limited_v_resource_alloc_fallback" not in exe_bytes:
            raise ValueError("Extracted executable lacks host-only marker")
        del exe_bytes

        def check(path):
            return subprocess.run([folder / PLAYER, "--headless", "--check-game", path],
                                  cwd=folder, capture_output=True, env=env, timeout=45,
                                  creationflags=subprocess.CREATE_NO_WINDOW)

        # 1. Missing game directory
        missing = check(folder)
        if missing.returncode != 1 or b"Select eboot.bin" not in missing.stderr:
            raise RuntimeError(f"Unexpected missing-game result {missing.returncode}: {missing.stderr!r}")

        # 2. Wrong eboot.bin fixture (exact size, wrong contents)
        wrong = base / "wrong_game"
        (wrong / "data").mkdir(parents=True)
        (wrong / "eboot.bin").write_bytes(b"\x00" * 2100166)
        wrong_res = check(wrong)
        if wrong_res.returncode != 1 or b"Unsupported eboot.bin" not in wrong_res.stderr:
            raise RuntimeError(f"Unexpected wrong-eboot result {wrong_res.returncode}: {wrong_res.stderr!r}")

        # 3. Matching supplied game installation
        valid = check(game.resolve())
        if valid.returncode or b"Compatible PCSG00272" not in valid.stdout:
            raise RuntimeError(f"Player preflight failed {valid.returncode}: {valid.stderr!r}")

        if list(isolated_appdata.rglob("*")):
            raise RuntimeError("Preflight --check-game wrote unexpected profile files")
        print("ZIP, checksum, license/notices, standalone dependencies, and clean-PATH game checks passed")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--msys", type=Path, default=Path("C:/msys64"))
    parser.add_argument("--runner", type=Path, default=RUNNER,
                        help="Override host-only runner path (AOT binaries are rejected)")
    parser.add_argument("--output", type=Path, default=None,
                        help="Override output ZIP path")
    parser.add_argument("--verify-only", type=Path, metavar="GAME_FOLDER",
                        help="Test the existing local host-only ZIP with no MSYS2 on PATH")
    args = parser.parse_args()
    if args.verify_only:
        verify_local(args.verify_only, args.output.resolve() if args.output else None)
    else:
        package(args.msys.resolve(), args.runner.resolve(), args.output.resolve() if args.output else None)
