# SPDX-License-Identifier: GPL-2.0-only
"""Record matching source archive URLs and Ubuntu checksums on the builder."""
from pathlib import Path
import subprocess as sp
import os

out = Path("build/native/SOURCES.txt")
firefox = ""
sources = {}
for row in Path("build/native-versions").read_text().splitlines():
    pkg, version, src = row.split()
    if pkg.partition(":")[0] == "firefox":
        firefox = version.split("~", 1)[0].split(":")[-1]
    else:
        name, release = src.split("=", 1)
        sources[name, release] = None

index = sp.check_output(["apt-cache", "--only-source", "showsrc",
                         *sorted(set(name for name, _ in sources))], text=True)
for record in index.split("\n\n"):
    keys = dict(line.split(": ", 1) for line in record.splitlines()
                if line[:1] != " " and ": " in line)
    pair = keys.get("Package"), keys.get("Version")
    if pair not in sources or "Directory" not in keys or "Checksums-Sha256:\n" not in record:
        continue
    urls = []
    for line in record.split("Checksums-Sha256:\n", 1)[1].splitlines():
        if not line.startswith(" "):
            break
        digest, size, file = line.split()
        urls.append(f"{digest}  https://archive.ubuntu.com/ubuntu/{keys['Directory']}/{file}")
    if urls:
        sources[pair] = urls

with out.open("w") as stream:
    print("https://github.com/UsherbTeam/usherb-kernel/tree/" + os.environ.get("GITHUB_SHA", "codex/usherb-console"), file=stream)
    if firefox:
        print("https://archive.mozilla.org/pub/firefox/releases/" + firefox + "/source/", file=stream)
    print("Ubuntu package notices in /usr/share/doc/<package>/copyright", file=stream)
    for (name, version), urls in sorted(sources.items()):
        print("\n" + name + "=" + version, file=stream)
        print(f"https://launchpad.net/ubuntu/+source/{name}/{version}", file=stream)
        if urls:
            print(*urls, sep="\n", file=stream)
