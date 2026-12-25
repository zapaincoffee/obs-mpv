#!/usr/bin/env python3
"""Copy libmpv and everything it needs into a plugin bundle.

Usage: bundle-libmpv.py <path to .plugin>

Libraries outside of the system are copied to Contents/Frameworks, all references
are made relative, and the bundle is signed again with $CODESIGN_IDENT (ad-hoc if
unset). References that are already relative to OBS (@rpath in the plugin itself)
are left alone.
"""

import os
import shutil
import subprocess
import sys
from pathlib import Path

SYSTEM_PREFIXES = ("/usr/lib/", "/System/")


def run(*args):
    return subprocess.run(args, check=True, capture_output=True, text=True).stdout


def references(binary):
    lines = run("otool", "-L", str(binary)).splitlines()[1:]
    return [line.split(" (compatibility")[0].strip() for line in lines if " (compatibility" in line]


def rpaths(binary):
    lines = run("otool", "-l", str(binary)).splitlines()
    return [
        lines[i + 2].split("path ", 1)[1].rsplit(" (offset", 1)[0]
        for i, line in enumerate(lines)
        if line.strip() == "cmd LC_RPATH"
    ]


def resolve(reference, library):
    """Return the real file a reference in a library points to."""
    folder = library.parent
    if reference.startswith("@rpath/"):
        name = reference[len("@rpath/") :]
        folders = [Path(p.replace("@loader_path", str(folder))) for p in rpaths(library)]
        candidates = [f / name for f in folders + [folder]]
    else:
        candidates = [Path(reference.replace("@loader_path", str(folder)))]
    for candidate in candidates:
        if candidate.exists():
            return candidate.resolve()
    sys.exit(f"error: cannot find {reference} needed by {library}")


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    plugin = Path(sys.argv[1])
    executable = plugin / "Contents/MacOS" / plugin.stem
    frameworks = plugin / "Contents/Frameworks"

    changes = {}  # binary in the bundle -> [(old reference, new reference)]
    sources = {}  # name in the bundle -> original file
    pending = []

    def bundle(source):
        name = source.name
        if name not in sources:
            sources[name] = source
            pending.append(source)
        elif sources[name] != source:
            sys.exit(f"error: two different libraries are named {name}")
        return name

    changes[executable] = [
        (ref, f"@loader_path/../Frameworks/{bundle(Path(ref).resolve(strict=True))}")
        for ref in references(executable)
        if ref.startswith("/") and not ref.startswith(SYSTEM_PREFIXES)
    ]
    if not pending:
        print("Nothing to bundle")
        return

    shutil.rmtree(frameworks, ignore_errors=True)
    frameworks.mkdir(parents=True)
    while pending:
        source = pending.pop()
        target = frameworks / source.name
        shutil.copyfile(source, target)
        target.chmod(0o755)
        own_id = run("otool", "-D", str(source)).splitlines()[1:]
        changes[target] = [
            (ref, f"@loader_path/{bundle(resolve(ref, source))}")
            for ref in references(source)
            if ref not in own_id and not ref.startswith(SYSTEM_PREFIXES)
        ]

    identity = os.environ.get("CODESIGN_IDENT") or "-"
    sign = ["codesign", "--force", "--sign", identity]
    if identity != "-":
        sign += ["--timestamp", "--options", "runtime"]

    for binary, edits in changes.items():
        args = [arg for old, new in edits for arg in ("-change", old, new)]
        if binary != executable:
            args += ["-id", f"@loader_path/{binary.name}"]
        run("install_name_tool", *args, str(binary))
        if binary != executable:
            run(*sign, str(binary))
    run(*sign, "--preserve-metadata=entitlements", str(plugin))
    print(f"Bundled {len(sources)} libraries into {frameworks}")


if __name__ == "__main__":
    try:
        main()
    except subprocess.CalledProcessError as error:
        sys.exit(f"error: {' '.join(error.cmd[:1])} failed: {error.stderr}")
