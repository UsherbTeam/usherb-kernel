# SPDX-License-Identifier: GPL-2.0-only
"""Opt-in Native diagnostic. Never register the vendor in a global GLVND path."""
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess as sp


def add_mesa_svga(volume):
    option = os.environ.get("USHERB_MESA_SVGA", "0")
    if option == "0":
        return
    if option != "1":
        raise ValueError("USHERB_MESA_SVGA must be zero or one")
    build = (Path(__file__).resolve().parents[1] / "build/mesa-svga").resolve(strict=True)
    libdir = "/usr/lib/usherb/mesa-svga"
    docdir = "/usr/share/doc/usherb-mesa-svga"
    glx = "libGLX_usherb_svga.so.0"
    egl = "libEGL_usherb_svga.so.0"
    gallium = "libgallium-usherb-26.0.0.so"
    programs = ("mesa-svga-check", "mesa-svga-gl", "mesa-svga-glx", "mesa-svga-report")
    manifest = json.loads((build / "verified.json").read_text(encoding="ascii"))
    if set(manifest) != {egl, glx, gallium, *programs}:
        raise ValueError("Unverified Mesa diagnostic tree")
    for name in (egl, glx, gallium, *programs):
        path = build / name
        if not path.is_file() or path.is_symlink():
            raise ValueError(f"Unexpected Mesa component {name}")
        dest = "/usr/bin/" if name == "mesa-svga-report" else libdir + "/"
        binary = volume.add(path, dest + name)
        if (hashlib.sha256(binary).hexdigest() != manifest[name] or
                not binary.startswith(b"\x7fELF\x02\x01") or binary[18:20] != b">\x00" or
                b"USHERB_MESA_TEST" in binary or b"host ioctl model" in binary):
            raise ValueError(f"Incorrect or model Mesa component {name}")
        if name == gallium and (b"Usherb Gallium SVGA (limited)" not in binary or
                                b"/dev/usherb3d" not in binary):
            raise ValueError("Missing real ioctl path in Mesa component")
        if name not in (egl, glx):
            volume.dependencies(path)

    # Resolve this one private SONAME without installing it as a system
    # library. Other dependencies must come from the build distribution.
    for vendor in (egl, glx):
        output = sp.check_output(["ldd", build / vendor], text=True,
                                 env={"LC_ALL": "C", "PATH": "/usr/bin:/bin",
                                      "LD_LIBRARY_PATH": str(build)})
        if "not found" in output:
            raise ValueError("Incomplete Mesa vendor dependencies")
        private = False
        for name, location in re.findall(r"^\s*(\S+) => (\S+) ", output, re.M):
            real = Path(location).resolve(strict=True)
            if name == gallium:
                if real != build / gallium:
                    raise ValueError("Wrong private Gallium")
                private = True
            elif real.is_relative_to("/usr"):
                volume.add(real, "/lib/x86_64-linux-gnu/" + name)
            else:
                raise ValueError(f"Unexpected Mesa dependency {name}")
        if not private:
            raise ValueError("Mesa vendor is not linked to the private Gallium")

    json_data = {"file_format_version": "1.0.0", "ICD": {"library_path": libdir + "/" + egl}}
    volume.files[libdir + "/vendor.json"] = json.dumps(json_data).encode("ascii")
    for item in ("verified.json", "license.rst", "README.md", "LICENSE"):
        volume.add(build / item, docdir + "/" + item)
    notices = sorted((build / "licenses").glob("*"))
    if not notices:
        raise ValueError("Missing Mesa notices")
    for notice in notices:
        if notice.is_file():
            volume.add(notice, docdir + "/licenses/" + notice.name)


if __name__ == "__main__":
    # Use the real package assembler in memory. Keep the desktop's
    # GLVND vendor directory and the ordinary library names untouched.
    from native_packages import Volume
    test = Volume()
    os.environ["USHERB_MESA_SVGA"] = "0"
    add_mesa_svga(test)
    if test.files:
        raise RuntimeError("Optional components included without opt-in")
    os.environ["USHERB_MESA_SVGA"] = "1"
    add_mesa_svga(test)
    if ("/usr/bin/mesa-svga-report" not in test.files or
            "/usr/lib/usherb/mesa-svga/vendor.json" not in test.files or
            any(name.startswith("/usr/share/glvnd/") for name in test.files)):
        raise RuntimeError("Private Mesa package layout")
    print("Private Mesa package verified without installing a system vendor")
