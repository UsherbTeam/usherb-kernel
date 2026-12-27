# SPDX-License-Identifier: GPL-2.0-only
"""Collect CPython modules as data. Never import or run code on the host."""
import io
from pathlib import PurePosixPath
import re
import zipfile

# C extensions must remain real files for dlopen. Keep modules useful for
# console work with no extra system dependencies beyond glibc and zlib.
EXTENSIONS = frozenset("""
    math cmath _statistics _random _json _csv _struct _bisect _heapq array
    _datetime _contextvars _opcode _typing _queue _elementtree _posixsubprocess
    _pickle _interpreters _interpqueues _interpchannels _blake2 _sha2 _sha3
    _md5 _sha1 _zoneinfo _multibytecodec binascii zlib
    unicodedata _string fcntl termios select _socket mmap errno
""".split())
OMIT = {"test", "tests", "ensurepip", "idlelib", "tkinter", "turtledemo",
        "site-packages", "dist-packages", "__pycache__", "venv"}


class PythonRuntime:
    def __init__(self):
        self.sources = {}
        self.extensions = {}
        self.version = None
        self.bytes = 0

    def capture(self, archive, member):
        parts = PurePosixPath(member.name).parts
        if (len(parts) < 4 or parts[:2] != ("usr", "lib") or
                not re.fullmatch(r"python3\.\d{1,2}", parts[2])):
            return False
        if not member.isfile() or OMIT.intersection(parts[3:]):
            return True
        if any(not re.fullmatch(r"[a-zA-Z0-9_+.-]+", p) or p == ".." for p in parts[3:]):
            return True
        extension = (len(parts) == 5 and parts[3] == "lib-dynload" and
                     parts[-1].endswith(".so") and parts[-1].split(".")[0] in EXTENSIONS)
        if not extension and not parts[-1].endswith(".py"):
            return True
        if self.version is not None and self.version != parts[2]:
            raise ValueError("Unsupported Arch Python layout")
        self.version = parts[2]
        self.bytes += member.size
        if self.bytes > 23 << 20 or len(self.sources) + len(self.extensions) >= 3000:
            raise ValueError("Python runtime too large")
        data = archive.extractfile(member).read()
        if extension:
            if data[:7] != b"\x7fELF\x02\x01\x01" or data[18:20] != b"\x3e\x00":
                raise ValueError("Invalid ELF dependency metadata")
            self.extensions["/".join(parts)] = (False, data)
        else:
            self.sources["/".join(parts[3:])] = data
        return True

    def finish(self, files):
        if not {"encodings/__init__.py", "encodings/utf_8.py", "os.py"} <= self.sources.keys():
            raise ValueError("Missing Python standard library")
        binary = files.get("usr/bin/" + self.version)
        if not binary or not binary[0]:
            raise ValueError("Unsupported Arch Python layout")
        files["usr/bin/python"] = files["usr/bin/python3"] = binary
        # CPython probes /usr/lib/pythonXY.zip. ZIP_STORED avoids needing
        # to import zlib before the codec registry has been initialized.
        buffer = io.BytesIO()
        with zipfile.ZipFile(buffer, "w", compression=zipfile.ZIP_STORED) as target:
            for path, data in sorted(self.sources.items()):
                target.writestr(zipfile.ZipInfo(path), data)
        files["usr/lib/" + self.version.replace(".", "") + ".zip"] = (False, buffer.getvalue())
        files.update(self.extensions)
