# SPDX-License-Identifier: GPL-2.0-only
"""Read or explicitly advance the kernel release. Builds never change it."""
from pathlib import Path
import re
import sys
import tempfile

VERSION = Path(__file__).resolve().parents[1] / "VERSION"


def check(value):
    # Linux x86-64 utsname.release has 65 bytes including the trailing NUL.
    if len(value) > 64 or not re.fullmatch(r"(?:0|[1-9][0-9]*)(?:\.(?:0|[1-9][0-9]*)){2}", value):
        raise SystemExit("VERSION must contain MAJOR.MINOR.PATCH (up to 64 characters)")
    return value


def main(args):
    value = check(VERSION.read_text(encoding="ascii").removesuffix("\n"))
    if args == ["--header"]:
        print(f'#define USHERB_VERSION "{value}"')
        return
    if args == ["--bump-patch"]:
        prefix, patch = value.rsplit(".", 1)
        value = check(f"{prefix}.{int(patch) + 1}")
        with tempfile.TemporaryDirectory(dir=VERSION.parent) as temp:
            path = Path(temp) / "VERSION"
            path.write_text(value + "\n", encoding="ascii")
            path.replace(VERSION)
    elif args:
        raise SystemExit("Usage: python3 host/version.py [--header | --bump-patch]")
    print(value)


if __name__ == "__main__":
    main(sys.argv[1:])
