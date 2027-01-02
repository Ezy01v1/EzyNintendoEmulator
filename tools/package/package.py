"""Makes a ZIP of ezyemu for another computer: the Release program, the parts of the Visual C++
runtime it uses, the instructions and the licences. Build the Release preset first.

    python tools/package/package.py [output folder, build/package by default]
"""
import pathlib
import re
import subprocess
import sys
import zipfile

HERE = pathlib.Path(__file__).resolve().parent
ROOT = HERE.parent.parent
BUILD = ROOT / "build" / "default"
PROGRAM = BUILD / "src" / "frontend" / "Release" / "ezyemu.exe"
RUNTIME = "VC/Redist/MSVC/*/x64/Microsoft.VC*.CRT"
LICENCES = {
    "SDL3.txt": BUILD / "_deps" / "sdl3-src" / "LICENSE.txt",
    "Dear ImGui.txt": BUILD / "_deps" / "imgui-src" / "LICENSE.txt",
    "AsmJit.txt": ROOT / "third_party" / "asmjit-LICENSE.md",
    "SameBoy.txt": HERE / "SameBoy.txt",  # the palettes of src/core/gb/compat_palettes.cpp
}


def runtime_folder():
    cache = (BUILD / "CMakeCache.txt").read_text(encoding="utf-8", errors="replace")
    studio = pathlib.Path(re.search(r"^CMAKE_GENERATOR_INSTANCE:INTERNAL=(.+)$", cache, re.M)[1])
    return sorted(studio.glob(RUNTIME))[-1]


def imported(program):
    """The DLLs of the Visual C++ runtime that a program names. Windows has all the others."""
    return sorted({n.decode().lower() for n in re.findall(rb"(?i)\b(?:msvcp|vcruntime|concrt)[0-9a-z_]*\.dll", program)})


def main():
    out = pathlib.Path(sys.argv[1]) if len(sys.argv) > 1 else ROOT / "build" / "package"
    program = PROGRAM.read_bytes()
    runtime = runtime_folder()
    files = {"ezyemu.exe": program}
    wanted = imported(program)
    while wanted:  # those parts name others
        name = wanted.pop()
        if name not in files:
            files[name] = (runtime / name).read_bytes()
            wanted += imported(files[name])
    files["LEEME.txt"] = b"\xef\xbb\xbf" + (HERE / "LEEME.txt").read_text(encoding="utf-8").replace("\n", "\r\n").encode("utf-8")
    for name, path in LICENCES.items():
        files["licencias/" + name] = path.read_bytes()

    version = subprocess.run(["git", "log", "-1", "--format=%cs", "HEAD"], cwd=ROOT, capture_output=True, text=True, check=True).stdout.strip()
    out.mkdir(parents=True, exist_ok=True)
    target = out / f"EzyNintendo-{version}.zip"
    with zipfile.ZipFile(target, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as package:
        for name, data in files.items():
            package.writestr("EzyNintendo/" + name, data)
    print(target)
    for name, data in files.items():
        print(f"  {len(data):>9}  {name}")


if __name__ == "__main__":
    main()
