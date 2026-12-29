#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Resolve PE imports and forwarded exports in the verified Wine tree.

Run in the configured tree. Do not fetch runtime files from DLL sites or use
the host's Wine. Resolve the public desktop before staging private diagnostics.
"""
from pathlib import Path
import re
import shutil
from struct import unpack_from
import subprocess as sp
import sys


def dll_name(raw):
    name = raw.decode("ascii").lower()
    if not re.fullmatch(r"[a-z0-9_][a-z0-9_-]*(?:\.[a-z0-9_-]+)*\.dll", name):
        raise ValueError(f"Unexpected Wine import: {name!r}")
    return name


def forwarder(target):
    module, _, symbol = target.rpartition(b".")
    if not module or not symbol:
        raise ValueError(f"Unexpected Wine forwarder: {target!r}")
    name = dll_name(module if module.lower().endswith(b".dll") else module + b".dll")
    return name, int(symbol[1:]) if symbol.startswith(b"#") else symbol


def imports(path):
    report = sp.check_output(["x86_64-w64-mingw32-objdump", "-p", str(path)])
    names = {dll_name(raw) for raw in re.findall(rb"^\s*DLL Name:\s*(\S+)", report, re.M | re.I)}
    # Forwarded exports are not in the import table. Wineboot needs
    # advapi32.SystemFunction036, which resolves to cryptbase.SystemFunction036.
    # Inspect the built PE so we only see exports for the selected machine.
    for target in re.findall(rb"\bForwarder RVA\s*--\s*(\S+)", report, re.I):
        names.add(forwarder(target)[0])
    for name in names:
        if name.startswith(("api-ms-", "ext-ms-")):
            continue  # apisetschema.dll redirects virtual contracts
        yield name


def build_dlls(out, missing):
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
    return todo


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
        todo = build_dlls(out, missing)
    print("Verified Wine PE imports and forwarders", len(done), "modules", flush=True)


def desktop_links(path):
    """Read PE32+ thunks to distinguish requested forwarders from unused exports."""
    data = path.read_bytes()

    def read(fmt, pos):
        return unpack_from("<" + fmt, data, pos)

    pe, = read("I", 60)
    if data[pe:pe + 6] != b"PE\0\0\x64\x86" or read("H", pe + 24) != (0x20b,):
        raise ValueError(f"Expected a Wine PE32+ image: {path.name}")
    count, = read("H", pe + 6)
    size, = read("H", pe + 20)
    sections = [read("III", pe + 24 + size + 40 * i + 12) for i in range(count)]

    def offset(rva):
        for start, length, pos in sections:
            if start <= rva < start + length:
                return pos + rva - start
        raise ValueError(f"Unmapped PE data in {path.name}")

    def string(rva):
        pos = offset(rva)
        return data[pos:data.index(b"\0", pos)]

    exports, length, imports_rva, _ = read("IIII", pe + 24 + 112)
    needed, links = set(), {}
    if imports_rva:
        pos = offset(imports_rva)
        while True:
            lookup, _, _, module, address = read("IIIII", pos)
            if not module:
                break
            pos += 20
            name = dll_name(string(module))
            thunk = offset(lookup or address)
            while (value := read("Q", thunk)[0]):
                symbol = value & 0xffff if value >> 63 else string(value + 2)
                needed.add((name, symbol))
                thunk += 8
    if exports and length:
        base, functions, names, table, labels, ordinals = read("IIIIII", offset(exports) + 16)
        for i in range(functions):
            rva, = read("I", offset(table) + 4 * i)
            if exports <= rva < exports + length:
                links[base + i] = forwarder(string(rva))
        for i in range(names):
            index, = read("H", offset(ordinals) + 2 * i)
            if base + index in links:
                rva, = read("I", offset(labels) + 4 * i)
                links[string(rva)] = links[base + index]
    return needed, links


def close_desktop(out):
    # Wine's shlwapi forwards ordinal 480 to wininet. A desktop which
    # never imports that ordinal does not need the networking stack.
    pending = {(p.name, None) for p in out.iterdir() if p.suffix in (".exe", ".dll", ".drv")}
    loaded, seen = {}, set()
    while pending:
        batch = pending - seen
        seen.update(batch)
        modules = {name for name, _ in batch if not name.startswith(("api-ms-", "ext-ms-"))}
        if len(loaded.keys() | modules) > 160:
            raise ValueError("Unexpectedly large Wine desktop")
        missing = sorted(name for name in modules if not (out / name).is_file())
        if missing:
            build_dlls(out, missing)
        pending = set()
        for name in sorted(modules - loaded.keys()):
            needed, loaded[name] = desktop_links(out / name)
            pending.update(needed)
        for name, symbol in batch:
            if symbol in loaded.get(name, {}):
                pending.add(loaded[name][symbol])
    # The pinned Explorer's UuidCreate path in rpcrt4 calls RtlGenRandom.
    # Require the known forwarder instead of accepting an empty export map.
    if loaded["advapi32.dll"].get(b"SystemFunction036") != ("cryptbase.dll", b"SystemFunction036"):
        raise ValueError("Missing Wine SystemFunction036 forwarder")
    dlls = sorted(name for name in loaded if name.endswith(".dll"))
    with (out / "SOURCE").open("a", encoding="ascii") as source:
        print("DESKTOP_DLLS=" + " ".join(dlls), file=source)
    print("Verified desktop PE imports and referenced forwarders", len(loaded), "modules", flush=True)


if __name__ == "__main__":
    if sys.argv[1:] == ["--desktop"]:
        close_desktop(Path("../result"))
    elif not sys.argv[1:]:
        close_imports(Path("../result"))
    else:
        raise SystemExit("usage: wine_pe_deps.py [--desktop]")
