"""Assemble the relocatable Windows launcher and its runtime dependencies."""

import argparse
import hashlib
import os
from pathlib import Path
import re
import shutil
import subprocess
import tarfile
import tempfile


def copy_pe_dependencies(root, ucrt, starting_files, objdump):
    dlls = {p.name.lower(): p for p in (ucrt / "bin").glob("*.dll")}
    visited = set()
    pending = list(starting_files)
    while pending:
        current = pending.pop()
        if current in visited:
            continue
        visited.add(current)
        headers = subprocess.check_output([objdump, "-p", str(current)], text=True)
        for name in re.findall(r"DLL Name:\s*(\S+)", headers):
            source = dlls.get(name.lower())
            if source is not None:
                target = root / source.name
                if not target.exists():
                    shutil.copy2(source, target)
                    pending.append(target)


def loader_cache(root, ucrt, query, runner):
    relative = Path("lib/gdk-pixbuf-2.0/2.10.0")
    loaders = sorted((root / relative / "loaders").glob("*.dll"))
    command = [*runner, str(query), *(str(path) for path in loaders)]
    env = dict(os.environ, PATH=str(ucrt / "bin") + os.pathsep + os.environ["PATH"])
    if os.name != "nt" and runner:
        env["WINEPATH"] = str(ucrt / "bin").replace("/", "\\").lstrip("\\")
        env["WINEPATH"] = "Z:\\" + env["WINEPATH"]
        command = [*runner, str(query), *("Z:" + str(path).replace("/", "\\") for path in loaders)]
    cache = subprocess.check_output(command, env=env, text=True)
    pattern = re.compile(r'^"[^"\n]*[/\\]+([\w-]+\.dll)"$', re.MULTILINE)
    cache, replaced = pattern.subn(lambda match: f'"{relative.as_posix()}/loaders/{match[1]}"', cache)
    if replaced != len(loaders) or not replaced:
        raise RuntimeError("Unable to generate a relocatable GdkPixbuf loader cache")
    (root / relative / "loaders.cache").write_text(cache, encoding="utf-8")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("ucrt", type=Path)
    parser.add_argument("tor_archive", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--objdump", default="objdump")
    parser.add_argument("--schema-tool", default="glib-compile-schemas")
    parser.add_argument("--wine", action="store_true")
    parser.add_argument("--prepared-cache", type=Path)
    args = parser.parse_args()
    ucrt = args.ucrt.resolve()
    source = Path(__file__).resolve().parent
    output = args.output.resolve()
    digest = "a604c095282582fb7a466a47c945715f0ea148cbe8bbfe71a070970c702dbbd9"
    with args.tor_archive.open("rb") as stream:
        if hashlib.file_digest(stream, "sha256").hexdigest() != digest:
            raise ValueError("Tor Expert Bundle SHA-256 mismatch")

    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="easytor-package-", dir=output.parent) as directory:
        stage = Path(directory)
        root = stage / "EasyTor"
        root.mkdir()
        with tarfile.open(args.tor_archive) as archive:
            archive.extractall(root, filter="data")

        entry_points = []
        for name in ("EasyTor.exe", "easytor-qr.exe", "easytor-moat.exe", "easytor-tor.exe",
                     "style.css", "LICENSE", "WINDOWS.md"):
            target = root / name
            shutil.copy2(source / name, target)
            if target.suffix == ".exe":
                entry_points.append(target)

        for name in ("gspawn-win64-helper.exe", "gspawn-win64-helper-console.exe"):
            target = root / name
            shutil.copy2(ucrt / "bin" / name, target)
            entry_points.append(target)

        pixbuf = Path("lib/gdk-pixbuf-2.0/2.10.0")
        loaders = root / pixbuf / "loaders"
        loaders.mkdir(parents=True)
        for module in (ucrt / pixbuf / "loaders").glob("*.dll"):
            target = loaders / module.name
            shutil.copy2(module, target)
            entry_points.append(target)
        copy_pe_dependencies(root, ucrt, entry_points, args.objdump)
        if args.prepared_cache:
            shutil.copy2(args.prepared_cache, root / pixbuf / "loaders.cache")
        else:
            loader_cache(root, ucrt, ucrt / "bin/gdk-pixbuf-query-loaders.exe",
                         ["wine"] if args.wine else [])

        for name in ("icons/Adwaita", "icons/hicolor", "glib-2.0/schemas", "mime", "licenses"):
            runtime_dir = ucrt / "share" / name
            if runtime_dir.is_dir():
                shutil.copytree(runtime_dir, root / "share" / name, dirs_exist_ok=True)
        shutil.copytree(ucrt / "etc/fonts", root / "etc/fonts")
        schemas = root / "share/glib-2.0/schemas"
        subprocess.run([args.schema_tool, str(schemas)], check=True)
        (root / "TOR-VERSION.txt").write_text(
            f"Tor Expert Bundle 16.0.4 (Windows x64)\nSHA-256 {digest}\n", encoding="utf-8")
        archive = shutil.make_archive(str(stage / "archive"), "zip", stage, "EasyTor")
        os.replace(archive, output)


if __name__ == "__main__":
    main()
