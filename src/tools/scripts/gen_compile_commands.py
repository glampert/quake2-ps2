#!/usr/bin/env python3
"""Write the repository's compile_commands.json for IntelliSense / clangd.

Usage, from the repository root (or `cmake --build build/debug --target compiledb`):
    python3 src/tools/scripts/gen_compile_commands.py

CMake writes a compile database into every build tree (CMAKE_EXPORT_COMPILE_COMMANDS, set by
the presets), with the exact per-file flags. This merges two of them into the one at the
repository root, where the editor looks: the debug build's, then the disc debug build's
entries for the sources under src/ only it compiles (ps2/fs/cdvd_device.cpp); its generated
files duplicate the debug build's. A tree that hasn't been configured yet is configured first
(`cmake --preset`), which is enough: the database is written at configure time.

The VU programs' generated headers (<build>/vu/*.vusl.h) only exist after a build, so build
the debug preset once for the renderer sources to resolve them.
"""

import json
import os
import subprocess
import sys

PRESETS = ["debug", "iso_debug"]


def main() -> int:
    root = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
    entries = []
    seen = set()

    src_dir = os.path.join(root, "src") + os.sep
    for index, preset in enumerate(PRESETS):
        database = os.path.join(root, "build", preset, "compile_commands.json")
        if not os.path.exists(database):
            print(f"gen_compile_commands: configuring the {preset} preset", file=sys.stderr)
            subprocess.run(["cmake", "--preset", preset], cwd=root, check=True,
                           stdout=subprocess.DEVNULL)
        with open(database, encoding="utf-8") as f:
            for entry in json.load(f):
                path = os.path.normpath(os.path.join(entry["directory"], entry["file"]))
                if path in seen or (index > 0 and not path.startswith(src_dir)):
                    continue
                seen.add(path)
                entries.append(entry)

    with open(os.path.join(root, "compile_commands.json"), "w", encoding="utf-8") as out:
        json.dump(entries, out, indent=2)
        out.write("\n")

    print(f"gen_compile_commands: wrote {len(entries)} entries", file=sys.stderr)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
