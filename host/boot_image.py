# SPDX-License-Identifier: GPL-2.0-only
"""Put the distribution's PID 1 and Usherb's stage scripts in the GRUB module."""
from pathlib import Path, PurePosixPath
import subprocess
import sys
import tarfile

from packages import ROOT, append, command, require, save


def import_init(path, files, manifest):
    require(command("dpkg-deb", "-f", path, "Architecture") == "amd64", "Expected amd64 runit")
    version = command("dpkg-deb", "-f", path, "Version")
    # Read the package as data. Never install an init package on the build host.
    with subprocess.Popen(["dpkg-deb", "--fsys-tarfile", path], stdout=subprocess.PIPE) as proc:
        with tarfile.open(fileobj=proc.stdout, mode="r|") as archive:
            for member in archive:
                if str(PurePosixPath(member.name)) not in (
                        "sbin/runit", "usr/sbin/runit", "usr/bin/runit", "bin/runit",
                        "lib/runit/runit", "usr/lib/runit/runit"):
                    continue
                if not member.isfile():
                    continue
                require(member.mode & 0o111 and 64 <= member.size <= 2**20, "Invalid runit program")
                data = archive.extractfile(member).read()
                require(data.startswith(b"\x7fELF\x02\x01\x01") and data[18:20] == b"\x3e\x00",
                        "Expected x86-64 runit")
                require("sbin/runit" not in files, "Duplicate runit")
                files["sbin/runit"] = (True, data)
        while proc.stdout.read(65536):
            pass
        require(proc.wait() == 0, "Could not read runit package")
    require("sbin/runit" in files, "Missing runit binary in package")
    print("PID 1: Ubuntu runit", version)
    manifest.append("apt runit " + version)


def build(target, archives):
    files, manifest = {}, []
    for archive in archives:
        if command("dpkg-deb", "-f", archive, "Package") == "runit":
            import_init(archive, files, manifest)
        else:
            append(files, manifest, archive)
    require("sbin/runit" in files, "Missing runit package")
    for stage in "123":
        files["etc/runit/" + stage] = (True, (ROOT / "init" / stage).read_bytes())
    save(target, files, manifest)


if __name__ == "__main__":
    build(Path(sys.argv[1]), [Path(arg).resolve() for arg in sys.argv[2:]])
