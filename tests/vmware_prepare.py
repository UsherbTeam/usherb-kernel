# SPDX-License-Identifier: GPL-2.0-only
"""Test the native VMX preparer in a disposable copy. No VMware or QEMU needed."""
import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
VMX = "Usherb.vmx"
RECORD = "Usherb.iso-path"


def prepare(folder, ok=True):
    if os.name == "nt":
        command = [os.environ["COMSPEC"], "/d", "/v:off", "/c", "prepare-vmware.cmd"]
        cwd = folder
    else:
        command = ["sh", folder / "prepare-vmware.sh"]
        cwd = folder.parent
    result = subprocess.run(command, cwd=cwd, env={**os.environ, "CI": "1"},
                            stdin=subprocess.DEVNULL, capture_output=True, timeout=30)
    if (result.returncode == 0) != ok:
        raise AssertionError((result.returncode, result.stdout, result.stderr))


def disks(folder):
    result = {}
    for path in folder.glob("*.vmdk"):
        h = hashlib.sha256()
        with path.open("rb") as stream:
            for data in iter(lambda: stream.read(1024 * 1024), b""):
                h.update(data)
        result[path.name] = h.digest()
    return result


def test(work):
    root = work / "Проект Usherb"
    (root / "host").mkdir(parents=True)
    shutil.copyfile(ROOT / "host/vmware.py", root / "host/vmware.py")
    build = [sys.executable, "host/vmware.py"]
    subprocess.run(build, cwd=root, check=True)
    folder = root / "build/vmware"
    template = (folder / "Usherb.vmx.in").read_bytes()
    assert template.count(b'ide1:0.fileName = "@INSTALL_ISO@"') == 1
    assert b'svga.maxWidth = "2560"' in template and b'svga.maxHeight = "1440"' in template
    assert b'svga.vramSize = "33554432"' in template
    assert not list(folder.glob("*.vmx"))
    original = disks(folder)
    assert len(original) == 4
    for script in ("prepare-vmware.sh", "prepare-vmware.cmd"):
        shutil.copyfile(ROOT / script, folder / script)
    prepare(folder, ok=False)  # missing CD
    assert not (folder / VMX).exists()
    (folder / "install.iso").write_bytes(b"fixture")
    (folder / VMX).write_bytes(b"unmanaged configuration")
    prepare(folder, ok=False)
    assert (folder / VMX).read_bytes() == b"unmanaged configuration"
    assert not (folder / RECORD).exists()
    (folder / VMX).unlink()
    if os.name != "nt":
        (folder / VMX).symlink_to("Usherb.vmx.in")
        prepare(folder, ok=False)
        assert (folder / VMX).is_symlink()
        (folder / VMX).unlink()

    prepare(folder)
    path = str(folder / "install.iso").encode("utf-8")
    expected = template.replace(b"@INSTALL_ISO@", path)
    assert (folder / VMX).read_bytes() == expected
    assert (folder / RECORD).read_bytes() == path
    stamp = (folder / VMX).stat().st_mtime_ns
    prepare(folder)
    assert (folder / VMX).stat().st_mtime_ns == stamp
    # A subsequent build must not overwrite an in-use workspace.
    result = subprocess.run(build, cwd=root, capture_output=True)
    assert result.returncode and (folder / VMX).read_bytes() == expected

    # Simulate settings saved by Workstation on an installed VM.
    updated = (expected.replace(b'ide1:0.startConnected = "TRUE"',
                                b'ide1:0.startConnected = "FALSE"')
               + b'annotation = "keep my settings"\n').replace(b"\n", b"\r\n")
    (folder / VMX).write_bytes(updated)
    folder = folder.rename(work / "Перенос & Usherb $1")
    for name in ("Usherb.vmx.lck", "running.vmss", "Usherb-000001.vmdk"):
        guard = folder / name
        if name.endswith(".lck"):
            guard.mkdir()
        else:
            guard.touch()
        prepare(folder, ok=False)
        assert (folder / VMX).read_bytes() == updated
        assert (folder / RECORD).read_bytes() == path
        if guard.is_dir():
            guard.rmdir()
        else:
            guard.unlink()

    for altered in (updated.replace(path, b"/custom/install.iso"),
                    updated + b'ide1:0.filename = "duplicate.iso"\r\n',
                    updated.replace(b'"Packages.vmdk"', b'"SomeoneElse.vmdk"')):
        (folder / VMX).write_bytes(altered)
        prepare(folder, ok=False)
        assert (folder / VMX).read_bytes() == altered
        assert (folder / RECORD).read_bytes() == path

    (folder / VMX).write_bytes(updated)
    prepare(folder)
    moved = str(folder / "install.iso").encode("utf-8")
    assert (folder / VMX).read_bytes() == updated.replace(path, moved)
    assert (folder / RECORD).read_bytes() == moved
    assert (folder / "Usherb.vmx.in").read_bytes() == template
    assert (folder / "install.iso").read_bytes() == b"fixture"
    assert disks(folder) == original
    print("VMX preparation, Unicode paths, relocation and disk preservation passed.")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as work:
        test(Path(work).resolve())
