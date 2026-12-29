#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Resolve PE imports and forwarded exports in the verified Wine tree.

Run in the configured tree. Do not fetch runtime files from DLL sites or use
the host's Wine. Only copy PE modules into the private diagnostic directory.
"""
from pathlib import Path
import re
import shutil
import subprocess as sp


def imports(path):
    report = sp.check_output(["x86_64-w64-mingw32-objdump", "-p", str(path)])
    names = re.findall(rb"^\s*DLL Name:\s*(\S+)", report, re.M | re.I)
    # Forwarded exports are not in the import table. Wineboot needs
    # advapi32.SystemFunction036, which resolves to cryptbase.SystemFunction036.
    # Inspect the built PE so we only see exports for the selected machine.
    for target in re.findall(rb"\bForwarder RVA\s*--\s*(\S+)", report, re.I):
        module, _, symbol = target.rpartition(b".")
        if not module or not symbol:
            raise ValueError(f"Unexpected Wine forwarder in {path.name}: {target!r}")
        names.append(module if module.lower().endswith(b".dll") else module + b".dll")
    for raw in names:
        name = raw.decode("ascii").lower()
        if not re.fullmatch(r"[a-z0-9_][a-z0-9_-]*(?:\.[a-z0-9_-]+)*\.dll", name):
            raise ValueError(f"Unexpected Wine import in {path.name}: {name!r}")
        if name.startswith(("api-ms-", "ext-ms-")):
            continue  # apisetschema.dll redirects virtual contracts
        yield name


def close_imports(out):
    done = set()
    todo = sorted(p for p in out.iterdir() if p.suffix in (".exe", ".dll", ".drv"))
    while todo:
        needed = {name for path in todo for name in imports(path)}
        done.update(path.name.lower() for path in todo)
        missing = sorted(needed - done)
        if not missing:
            break
        if len(done) + len(missing) > 160:
            raise ValueError("Unexpectedly large Wine module set")
        targets = []
        for name in missing:
            directory = Path("dlls") / name[:-4]
            if not (directory / "Makefile.in").is_file():
                raise ValueError(f"No Wine build target for {name}")
            targets.append(directory / "x86_64-windows" / name)
        print("Additional Wine PE dependencies", *missing, flush=True)
        sp.run(["make", "-s", "-j3", *map(str, targets)], check=True)
        todo = []
        for path in targets:
            dest = out / path.name
            with path.open("rb") as src, dest.open("xb") as dst:
                shutil.copyfileobj(src, dst)
            todo.append(dest)
    print("Verified Wine PE imports and forwarders", len(done), "modules", flush=True)


if __name__ == "__main__":
    close_imports(Path("../result"))
