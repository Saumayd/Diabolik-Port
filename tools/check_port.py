"""Read-only consistency checks for a VitaRecomp target. Requires Python 3.11+."""

import argparse
import csv
import hashlib
import json
from pathlib import Path
import re
import sys
import tomllib


ROOT = Path(__file__).resolve().parents[1]
STAGES = ("scaffold", "input", "analysis", "generated", "configured", "build")


def require(condition, message):
    if not condition:
        raise ValueError(message)


def artifact(path):
    require(path.is_file() and path.stat().st_size, f"Missing or empty file {path}")
    return path


def check(args):
    name = args.target
    require(re.fullmatch(r"[a-z0-9_]+", name), "Use the target folder name, e.g. limited_v")
    target = ROOT / "targets" / name
    with artifact(target / "config/game.toml").open("rb") as f:
        profile = tomllib.load(f)
    game = profile["game"]
    title = game["title_id"]
    require(re.fullmatch(r"[A-Z0-9]+", title), "Invalid title_id")
    base = int(str(game["load_base"]), 0)
    launcher = artifact(target / "src/main.cpp").read_text(encoding="utf-8")
    literal = re.search(r'\btitle_id\s*=\s*"([^"]+)"', launcher)
    require(not literal or literal[1] == title, "Launcher and game.toml title IDs differ")
    cmake = artifact(target / "CMakeLists.txt").read_text(encoding="utf-8")
    exe = re.search(r"add_executable\(\s*([\w.-]+)", cmake)
    require(exe, "Missing literal add_executable target")
    print(f"Scaffold  {name}  {title}  base {base:#010x}  executable {exe[1]}")
    if args.through == "scaffold":
        return

    vfs = profile["vfs"]
    app = ROOT / vfs["app_root"]
    if name == "limited_v" and (ROOT / "gamefile/app" / title).is_dir():
        app = ROOT / "gamefile/app" / title
    binary = artifact(args.eboot or app / "eboot.bin")
    saves = (ROOT / vfs["savedata_root"]).resolve()
    for folder in (binary.resolve().parent, (ROOT / vfs["patch_root"]).resolve()):
        require(not (saves.is_relative_to(folder) or folder.is_relative_to(saves)),
                f"Save and input directories overlap: {saves} and {folder}")
    with binary.open("rb") as f:
        digest = hashlib.file_digest(f, "sha256").hexdigest()
    print(f"Input     {binary}\nSHA-256   {digest}\nSaves     {saves}")
    require(not args.sha256 or args.sha256.lower() == digest, "Unexpected executable hash")
    if args.through == "input":
        return

    path = args.report or ROOT / "analysis" / f"{title.lower()}_report.json"
    report = json.loads(artifact(path).read_text(encoding="utf-8"))
    require(report["machine"] == 40, "Expected an ARM target")
    require(Path(report["source"]).name == binary.name, "Report names another input")
    entry = int(report["effective_entry"], 0)
    require(entry and not report["relocations"]["invalid"], "Check entry and invalid relocations")
    for suffix, key in (("_imports", "imports_total"), ("_functions_auto", "functions_discovered")):
        csv_path = path.with_name(path.stem + suffix + ".csv")
        with artifact(csv_path).open(encoding="utf-8-sig", newline="") as f:
            rows = list(csv.DictReader(f))
        require(len(rows) == report[key], f"Row count mismatch in {csv_path.name}")
        if suffix == "_functions_auto":
            functions = {int(row["address"], 0) for row in rows}
    require(entry in functions, "Entry missing from discovered functions")
    print(f"Analysis  entry {entry:#010x}, {len(functions)} addresses, "
          f"{report['imports_total']} imports, {report['unsupported_instructions']} unsupported "
          f"instructions, {report['relocations']['unsupported']} unsupported relocations")
    if args.through == "analysis":
        return

    generated = args.generated or target / "generated"
    manifest = artifact(generated / "recomp_manifest.cmake").read_text(encoding="utf-8")
    units = re.findall(r'/(unit_\d+\.cpp)"', manifest)
    require(units and len(units) == len(set(units)) and '/recomp_register.cpp"' in manifest,
            "Missing or duplicate entries in generated manifest")
    for unit in units:
        artifact(generated / unit)
    registry = artifact(generated / "recomp_register.cpp").read_text(encoding="utf-8")
    registered = {int(x, 16) for x in re.findall(r"rt\.register_function\((0x[\da-fA-F]+)", registry)}
    require(registered == functions, f"Registry mismatch: {len(functions - registered)} missing, "
            f"{len(registered - functions)} extra. Check report, load base and generated directory")
    print(f"Generated {len(units)} units, registration addresses match the analysis")
    if args.through == "generated":
        return

    build = ROOT / "build"
    cache = artifact(build / "CMakeCache.txt").read_text(encoding="utf-8")
    settings = dict(re.findall(r"^(\w+):\w+=(.*)$", cache, re.MULTILINE))
    require(Path(settings["CMAKE_HOME_DIRECTORY"]).resolve() == ROOT, "Cache belongs to another checkout")
    require(settings["VITARECOMP_TARGET"] == name, "Another game is selected in build")
    require(settings["CMAKE_GENERATOR"] == "Ninja", "Expected the existing Ninja build")
    require(Path(settings[f"{name.upper()}_GENERATED_DIR"]).resolve() == generated.resolve(),
            "Build selects a different generated directory")
    print(f"Configured Ninja target {name}")
    if args.through == "configured":
        return
    print("Build    ", artifact(build / "targets" / name / (exe[1] + ".exe")))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("target", help="Folder under targets/")
    parser.add_argument("--through", choices=STAGES, default="build")
    parser.add_argument("--eboot", type=Path, help="Override the local executable path")
    parser.add_argument("--sha256", help="Expected SHA-256 for this version of the input")
    parser.add_argument("--report", type=Path, help="Override the analyzer JSON path")
    parser.add_argument("--generated", type=Path, help="Override the generated source directory")
    try:
        check(parser.parse_args())
    except (OSError, ValueError, KeyError, TypeError, csv.Error) as error:
        sys.exit(f"Check failed: {error}")
