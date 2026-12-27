# SPDX-License-Identifier: GPL-2.0-only
"""Report actual results. An installed package does not imply a rendered frame."""
from pathlib import Path
import os
import shutil
from native_packages import BUILD, PROGRAMS


def report():
    lines = ["Usherb Native " + Path("VERSION").read_text().strip(),
             "Revision " + os.getenv("GITHUB_SHA", "local"),
             "QEMU with VMware SVGA, four IDE volumes. E1000 NAT for network tests only", "",
             "Application   --version    First frame   Input test"]
    for name in PROGRAMS:
        results = ["PASS" if (BUILD / (name + "." + step + "-ok")).is_file()
                   else "UNCONFIRMED" for step in ("version", "frame", "input")]
        lines.append(f"{name:13} {results[0]:12} {results[1]:12} {results[2]}")
    lines += ["", "Firefox local HTML on direct launch     "
              + ("PASS" if (BUILD / "firefox.url-ok").is_file() else "UNCONFIRMED"),
              "i386 dynamic PIE and ET_EXEC with glibc  "
              + ("PASS" if (BUILD / "glibc32-ok").is_file() else "UNCONFIRMED"),
              "i386 local sockets and socketcall       "
              + ("PASS" if (BUILD / "socket32-ok").is_file() else "UNCONFIRMED"),
              "Descriptor transfer amd64 <-> i386     "
              + ("PASS" if (BUILD / "crossmsg-ok").is_file() else "UNCONFIRMED"),
              "i386 SysV semaphores, FIFO and epoll    "
              + ("PASS" if (BUILD / "ipc32-ok").is_file() else "UNCONFIRMED"),
              "E1000 parallel TCP transfers            "
              + ("PASS" if (BUILD / "tcp-ok").is_file() else "UNCONFIRMED"),
              "Resolver and certificate-verified HTTPS "
              + ("PASS" if (BUILD / "https-ok").is_file() else "UNCONFIRMED"),
              "Firefox public HTTPS                    "
              + ("PASS" if (BUILD / "firefox.web-ok").is_file() else "UNCONFIRMED"),
              "Firefox HTTPS via F3 and Ctrl+L         "
              + ("PASS" if (BUILD / "firefox.browse-ok").is_file() else "UNCONFIRMED"),
              "Two native windows, drag and activation "
              + ("PASS" if (BUILD / "windows-ok").is_file() else "UNCONFIRMED"),
              "Steam package download and sealed ELF   "
              + ("PASS" if (BUILD / "steam-fetch-ok").is_file() else "UNCONFIRMED"),
              "Steam is not bundled. The optional steam-probe does not test login or gameplay.",
              "", "PASS only covers the tested operation. It does not certify full application functionality.",
              "UNCONFIRMED means the operation failed or did not complete during the probe.",
              "Input tests use the guest keyboard and mouse. Kate saves a file, Dolphin creates a directory,",
              "Konsole runs a Bash command and Firefox loads a local two-colour HTML document."]
    if (BUILD / "qt6pad.png").exists():
        shutil.copyfile(BUILD / "qt6pad.png", BUILD / "native/qt6pad.png")
    for item in BUILD.glob("ushell2*.p*"):
        shutil.copyfile(item, BUILD / "native" / item.name)
    text = "\n".join(lines) + "\n"
    (BUILD / "native/native-checks.txt").write_text(text)
    print(text)
    if os.getenv("GITHUB_STEP_SUMMARY"):
        with open(os.environ["GITHUB_STEP_SUMMARY"], "a") as out:
            print("~~~text\n" + text + "~~~", file=out)


if __name__ == "__main__":
    report()
