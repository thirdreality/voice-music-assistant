#!/usr/bin/env python3
"""Run a C++ simulation with the Buildroot target's compiler, libraries and QEMU.

Requires an existing linux-voice-assistant-cpp build. Product sources or headers
that differ from the Buildroot copy are recompiled privately for this run.
"""
import argparse
import concurrent.futures
import filecmp
from pathlib import Path
import shlex
import subprocess
import tempfile


def main():
    package = Path(__file__).resolve().parents[1]
    output = package.parents[3] / "output/3reality_trspk"
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("test", type=Path)
    parser.add_argument("test_args", nargs="*", help="arguments passed to the simulated binary")
    parser.add_argument("--build", type=Path,
                        default=output / "build/linux-voice-assistant-cpp-1.0.0")
    args = parser.parse_args()
    build = args.build.resolve()
    source = package / "src"
    afe = package.parent / "tr-afe"
    built_source = build / "src"
    changed = {old.resolve() for old in built_source.rglob("*") if old.is_file()
               and (not (new := source / old.relative_to(built_source)).exists()
                    or not filecmp.cmp(old, new, shallow=False))}
    if not (build / "CMakeFiles/linux-voice-assistant-cpp.dir/link.txt").exists():
        parser.error("build linux-voice-assistant-cpp first or pass --build")

    with tempfile.TemporaryDirectory(prefix="lva-target-test-") as directory:
        tmp = Path(directory)

        def build_target(name, binary, test=None):
            target = build / "CMakeFiles" / (name + ".dir")
            flags = dict(line.split(" = ", 1) for line in (target / "flags.make").read_text().splitlines()
                         if " = " in line)
            link = shlex.split((target / "link.txt").read_text())
            compiler = link[0]
            sysroot_flag = next(arg for arg in link if arg.startswith("--sysroot="))
            includes = ["-I" + str(afe / "include"), "-I" + str(source), *shlex.split(flags["CXX_INCLUDES"])]
            compile_args = [compiler, sysroot_flag, *shlex.split(flags["CXX_DEFINES"]),
                            *includes, *shlex.split(flags["CXX_FLAGS"])]
            commands = []
            for index, arg in enumerate(link):
                if not arg.startswith("CMakeFiles/" + name + ".dir/src/") or not arg.endswith(".cpp.o"):
                    continue
                obj = build / arg
                rel = Path(arg).relative_to(target.relative_to(build)).with_suffix("")
                if test is not None and rel == Path("src/main.cpp"):
                    src = test.resolve()
                else:
                    depfile = obj.with_suffix(".o.d")
                    deps = shlex.split(depfile.read_text().replace("\\\n", " ").partition(":")[2])
                    uses_afe = any("/tr_afe/" in dep for dep in deps)
                    if not uses_afe and not changed.intersection(Path(dep) for dep in deps) and all(
                        Path(dep).stat().st_mtime_ns <= obj.stat().st_mtime_ns
                        for dep in deps if dep.startswith(str(built_source) + "/")
                    ):
                        continue
                    src = package / rel
                replacement = tmp / name / rel.with_suffix(".o")
                replacement.parent.mkdir(parents=True, exist_ok=True)
                commands.append([*compile_args, "-c", str(src), "-o", str(replacement)])
                link[index] = str(replacement)
            # Match the local capture sources even before Buildroot restages tr-afe.
            for index, arg in enumerate(link):
                if arg.endswith("/libtr_afe.a") or arg == "-ltr_afe":
                    objects = []
                    for src in sorted((afe / "src").glob("*.cpp")):
                        obj = tmp / (src.stem + ".o")
                        commands.append([*compile_args, "-c", str(src), "-o", str(obj)])
                        objects.append(str(obj))
                    link[index:index + 1] = objects
                    break
            with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
                list(pool.map(lambda cmd: subprocess.run(cmd, cwd=build, check=True), commands))
            link[link.index("-o") + 1] = str(binary)
            if test is not None:
                link = [str(tmp / "liblva_speech.so") if arg == "liblva_speech.so" else arg for arg in link]
            subprocess.run(link, cwd=build, check=True)
            return Path(sysroot_flag.split("=", 1)[1])

        build_target("lva_speech", tmp / "liblva_speech.so")
        binary = tmp / "simulation"
        sysroot = build_target("linux-voice-assistant-cpp", binary, args.test)
        # The target DT_RPATH may precede LD_LIBRARY_PATH. Load the freshly linked speech runtime.
        subprocess.run(["qemu-aarch64-static", "-L", str(sysroot), "-E",
                        f"LD_PRELOAD={tmp / 'liblva_speech.so'}", "-E",
                        f"LD_LIBRARY_PATH={tmp}:{build}:{sysroot / 'usr/lib'}:{output / 'target/usr/lib'}",
                        str(binary), *args.test_args], check=True)


if __name__ == "__main__":
    main()
