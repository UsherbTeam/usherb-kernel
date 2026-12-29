# SPDX-License-Identifier: GPL-2.0-only
"""Report actual results. An installed package does not imply a rendered frame."""
from pathlib import Path
import os
import shutil
from native_packages import BUILD, PROGRAMS


def report():
    lines = ["Usherb Native " + Path("VERSION").read_text().strip(),
             "Revision " + os.getenv("GITHUB_SHA", "local"),
             "QEMU with VMware SVGA at up to 1080p and standard VGA at 1440p",
             "VMMouse tests use QEMU vmport. Physical VMware Workstation and GPU remain unverified.",
             "Configured RAM in MiB " + (BUILD / "native/RAM").read_text().strip(), "",
             "Application   --version    First frame   Input test"]
    for name in PROGRAMS:
        results = ["PASS" if (BUILD / (name + "." + step + "-ok")).is_file()
                   else "UNCONFIRMED" for step in ("version", "frame", "input")]
        lines.append(f"{name:13} {results[0]:12} {results[1]:12} {results[2]}")
    lines += ["", "Firefox local HTML on direct launch     "
              + ("PASS" if (BUILD / "firefox.url-ok").is_file() else "UNCONFIRMED"),
              "Native CD, pre-write registration, boot "
              + ("PASS" if (BUILD / "native-install-ok").is_file() else "UNCONFIRMED"),
              "Native accounts and second login        "
              + ("PASS" if (BUILD / "accounts-ok").is_file() else "UNCONFIRMED"),
              "File and directory events, i386 + amd64 "
              + ("PASS" if (BUILD / "inotify-ok").is_file() else "UNCONFIRMED"),
              "D-Bus session ListNames and shutdown    "
              + ("PASS" if (BUILD / "dbus-ok").is_file() else "UNCONFIRMED"),
              "Named shared memory and unlink         "
              + ("PASS" if (BUILD / "devshm-ok").is_file() else "UNCONFIRMED"),
              "Low Win64 reservations and shared data "
              + ("PASS" if (BUILD / "lowvm-ok").is_file() else "UNCONFIRMED"),
              "Proton -> Wine loader and server IPC   "
              + ("PASS" if (BUILD / "valve-wine-ok").is_file() else "UNCONFIRMED"),
              "Windows PE64 output and exit 73         "
              + ("PASS" if (BUILD / "valve-pe-ok").is_file() else "UNCONFIRMED"),
              "Beacon Run PE64, moves and exit 74      "
              + ("PASS" if (BUILD / "valve-game-ok").is_file() else "UNCONFIRMED"),
              "Proton 11 session -> Wine -> Beacon Run "
              + ("PASS" if (BUILD / "proton-game-ok").is_file() else "UNCONFIRMED"),
              "Proton 11 launcher and lock (no game)   "
              + ("PASS" if (BUILD / "proton-launcher-ok").is_file() else "UNCONFIRMED"),
              "Bwrap private PT_INTERP and tamper test "
              + ("PASS" if (BUILD / "private-interp-ok").is_file() else "UNCONFIRMED"),
              "Home hard links across two guest boots  "
              + ("PASS" if (BUILD / "hardlinks-ok").is_file() else "UNCONFIRMED"),
              "Private tmpfs, remount and pivot_root   "
              + ("PASS" if (BUILD / "mountns-ok").is_file() else "UNCONFIRMED"),
              "Ubuntu Bubblewrap and X11 socket bind   "
              + ("PASS" if (BUILD / "bwrap-ok").is_file() else "UNCONFIRMED"),
              "ID maps, restrictions and subreapers    "
              + ("PASS" if (BUILD / "userns-ok").is_file() else "UNCONFIRMED"),
              "i386 dynamic PIE and ET_EXEC with glibc  "
              + ("PASS" if (BUILD / "glibc32-ok").is_file() else "UNCONFIRMED"),
              "i386 local sockets and socketcall       "
              + ("PASS" if (BUILD / "socket32-ok").is_file() else "UNCONFIRMED"),
              "Descriptor transfer amd64 <-> i386     "
              + ("PASS" if (BUILD / "crossmsg-ok").is_file() else "UNCONFIRMED"),
              "Linux signalfd on amd64 and i386        "
              + ("PASS" if (BUILD / "signalfd-ok").is_file() else "UNCONFIRMED"),
              "i386 SysV semaphores, FIFO and epoll    "
              + ("PASS" if (BUILD / "ipc32-ok").is_file() else "UNCONFIRMED"),
              "glibc cancellation of worker in ppoll  "
              + ("PASS" if (BUILD / "pthreadcancel-ok").is_file() else "UNCONFIRMED"),
              "i386 DNS and TCP to Valve, UID 1000     "
              + ("PASS" if (BUILD / "inet32-ok").is_file() else "UNCONFIRMED"),
              "E1000 parallel TCP transfers            "
              + ("PASS" if (BUILD / "tcp-ok").is_file() else "UNCONFIRMED"),
              "E1000 DHCP after link down / link up    "
              + ("PASS" if (BUILD / "reconnect-ok").is_file() else "UNCONFIRMED"),
              "Resolver and certificate-verified HTTPS "
              + ("PASS" if (BUILD / "https-ok").is_file() else "UNCONFIRMED"),
              "Firefox public HTTPS                    "
              + ("PASS" if (BUILD / "firefox.web-ok").is_file() else "UNCONFIRMED"),
              "Firefox HTTPS via F3 and Ctrl+L         "
              + ("PASS" if (BUILD / "firefox.browse-ok").is_file() else "UNCONFIRMED"),
              "Firefox second origin and history Back  "
              + ("PASS" if (BUILD / "firefox.history-ok").is_file() else "UNCONFIRMED"),
              "Two native windows, drag and activation "
              + ("PASS" if (BUILD / "windows-ok").is_file() else "UNCONFIRMED"),
              "High RAM readback, sysinfo and meminfo  "
              + ("PASS" if (BUILD / "native-ram-ok").is_file() else "UNCONFIRMED"),
              "VMMouse and PS/2 cursor targets at QHD  "
              + ("PASS" if (BUILD / "mouse-ok").is_file() else "UNCONFIRMED"),
              "Qt 6 input and exit at 720p and 1440p  "
              + ("PASS" if (BUILD / "qt-window-ok").is_file() else "UNCONFIRMED"),
              "Early close and unsaved editor data     "
              + ("PASS" if (BUILD / "window-exit-ok").is_file() else "UNCONFIRMED"),
              "Seccomp i386/amd64, TSYNC, x64 SIGSYS "
              + ("PASS" if (BUILD / "filters-ok").is_file() else "UNCONFIRMED"),
              "Mesa SVGA, no-device handling in QEMU  "
              + ("PASS" if (BUILD / "mesa-nodevice-ok").is_file() else "UNCONFIRMED"),
              "VMware hardware rendering              UNCONFIRMED (run mesa-svga-report on Workstation)",
              "Software Mesa GLX context (CPU)        "
              + ("PASS" if (BUILD / "glx-ok").is_file() else "UNCONFIRMED"),
              "Mesa CPU Vulkan amd64 render + readback "
              + ("PASS" if (BUILD / "vk64-ok").is_file() else "UNCONFIRMED"),
              "Mesa CPU Vulkan i386 render + readback  "
              + ("PASS" if (BUILD / "vk32-ok").is_file() else "UNCONFIRMED"),
              "Vulkan to X11 window amd64 + i386      "
              + ("PASS" if (BUILD / "vk-x11-ok").is_file() else "UNCONFIRMED"),
              "Ubuntu X clock in a desktop window     "
              + ("PASS" if (BUILD / "xwindow-ok").is_file() else "UNCONFIRMED"),
              "Shift Lane X11, steering, pause, exit   "
              + ("PASS" if (BUILD / "shift-lane-ok").is_file() else "UNCONFIRMED"),
              "Game grant, transfer and revocation    "
              + ("PASS" if (BUILD / "wine-approval-ok").is_file() else "UNCONFIRMED"),
              "Win32 GDI game, three desktop clicks   "
              + ("PASS" if (BUILD / "wine-desktop-ok").is_file() else "UNCONFIRMED"),
              "Steam Play tool, offline Win32 sample  "
              + ("PASS" if (BUILD / "wine-play-ok").is_file() else "UNCONFIRMED"),
              "Approved folder, changed file and save "
              + ("PASS" if (BUILD / "wine-folder-ok").is_file() else "UNCONFIRMED"),
              "Steam package download and sealed ELF   "
              + ("PASS" if (BUILD / "steam-fetch-ok").is_file() else "UNCONFIRMED"),
              "Steam is not bundled. The optional steam-probe does not test login or gameplay.",
              "", "PASS only covers the tested operation. It does not certify full application functionality.",
              "UNCONFIRMED means the operation failed or did not complete during the probe.",
              "Input tests use the guest keyboard and mouse. Kate saves a file, Dolphin creates a directory,",
              "Konsole runs a Bash command and Firefox loads a local two-colour HTML document."]
    lines += ["", "Elapsed seconds to first frame in separate cold QEMU runs.",
              "Shared CI machine, software CPU emulation. Not a VMware benchmark."]
    for name in PROGRAMS:
        log = BUILD / (name + ".log")
        prefix = name + " cold launch to first frame, seconds "
        if log.is_file():
            for row in log.read_text(errors="replace").splitlines():
                if row.startswith(prefix) and row[len(prefix):].replace(".", "", 1).isdigit():
                    lines.append(f"{name:13} {row[len(prefix):]}")
                    break
    if (BUILD / "qt6pad.png").exists():
        shutil.copyfile(BUILD / "qt6pad.png", BUILD / "native/qt6pad.png")
    for item in BUILD.glob("native-qt-window-qhd*.png"):
        shutil.copyfile(item, BUILD / "native" / item.name)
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
