"""Export the committed developer preview without local inputs or Git history."""
from hashlib import sha256
from pathlib import Path
import argparse
import re
import subprocess
import zipfile

ROOT = Path(__file__).resolve().parents[1]
# Accept source layouts explicitly. An unexpected tracked file fails the
# whole export so it cannot silently enter GitHub's own source archives.
FILES = re.compile(
    r"(?:\.gitignore|\.gitattributes|\.github/workflows/windows\.yml"
    r"|LICENSE|(?:README|BUILDING|PLAYING|PORTING_PIPELINE|RELEASE)\.md|Play Diabolik Port\.cmd"
    r"|(?:hle/|targets/)?CMakeLists\.txt|cmake/(?:BuildLock\.cmake|ninja_locked\.py\.in)"
    r"|(?:hle/)?(?:include/(?:vitahle|vitarecomp)|src)/[a-z0-9_]+\.(?:cpp|hpp)"
    r"|targets/(?:limited_v|more_blood)/(?:CMakeLists\.txt|config/game\.toml|src/main\.cpp|src/windows_player\.hpp)"
    r"|tools/(?:vita_(?:analyze|recomp)\.cpp|(?:check_port|package_source|package_windows)\.py)"
    r"|tools/runtime_notices/(?:sources|mingw-w64-(?:ffmpeg|lame|libtheora|libvorbis|libvpx|opencore-amr|x264|x265|xvidcore)-[0-9A-Za-z.-]+)\.txt"
    r"|tests/[a-z0-9_]+\.(?:cpp|hpp))"
)


def git(*args):
    return subprocess.check_output(["git", *args], cwd=ROOT)


def source_files():
    for entry in git("ls-tree", "-rz", "HEAD").split(b"\0"):
        if not entry:
            continue
        info, path = entry.decode().split("\t", 1)
        mode, kind, oid = info.split()
        if kind != "blob" or mode not in {"100644", "100755"} or not FILES.fullmatch(path):
            raise ValueError(f"Unexpected tracked path or mode: {path}")
        data = git("cat-file", "blob", oid)
        if b"\0" in data or len(data) > 1024 * 1024:
            raise ValueError(f"Binary or oversized file: {path}")
        data.decode("utf-8")
        if path.endswith(".cmd"):
            data = data.replace(b"\r\n", b"\n").replace(b"\n", b"\r\n")
        yield path, data


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    files = dict(source_files())
    version = re.search(rb"project\(DiabolikPort VERSION ([0-9.]+) ", files["CMakeLists.txt"])[1].decode()
    name = f"Diabolik-Port-{version}-source"
    args.output.mkdir(parents=True, exist_ok=True)
    archive = args.output / (name + ".zip")
    with zipfile.ZipFile(archive, "w") as out:
        for path, data in sorted(files.items()):
            info = zipfile.ZipInfo(f"{name}/{path}")
            info.create_system = 3
            info.external_attr = 0o100644 << 16
            out.writestr(info, data, compress_type=zipfile.ZIP_DEFLATED)
    with zipfile.ZipFile(archive) as check:
        if check.testzip() or len(check.namelist()) != len(files):
            raise ValueError("Archive verification failed")
    digest = sha256(archive.read_bytes()).hexdigest()
    archive.with_suffix(".zip.sha256").write_bytes(f"{digest}  {archive.name}\n".encode())
    print(f"{len(files)} files in {archive.name}  {digest}")


if __name__ == "__main__":
    main()
