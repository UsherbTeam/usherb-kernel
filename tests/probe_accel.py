# SPDX-License-Identifier: GPL-2.0-only
"""Select a working accelerator before the Native test job boots any disks."""
import json
import os
import subprocess


def select_accel():
    if not os.access("/dev/kvm", os.R_OK | os.W_OK):
        print("No read/write access to /dev/kvm")
        return "tcg"
    commands = [{"execute": name} for name in ("qmp_capabilities", "query-kvm", "query-cpus-fast", "quit")]
    try:
        # A monitor that just accepts "quit" can exit before KVM setup.
        # Require a positive KVM reply and an instantiated virtual CPU.
        result = subprocess.run(
            ["qemu-system-x86_64", "-machine", "pc,vmport=off", "-accel", "kvm",
             "-cpu", "host,+rdrand,enforce", "-m", "128M", "-nodefaults",
             "-display", "none", "-S", "-qmp", "stdio"],
            input="".join(json.dumps(command) + "\n" for command in commands),
            text=True, stdout=subprocess.PIPE, timeout=10, check=True)
        replies = [json.loads(line).get("return") for line in result.stdout.splitlines()]
        enabled = any(isinstance(reply, dict) and reply.get("enabled") for reply in replies)
        cpu = any(isinstance(reply, list) and reply and reply[0].get("cpu-index") == 0
                  for reply in replies)
        if enabled and cpu:
            return "kvm"
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        print("KVM probe unavailable:", error)
    return "tcg"


if __name__ == "__main__":
    accel = select_accel()
    print("Native test accelerator:", accel)
    with open(os.environ["GITHUB_ENV"], "a") as env:
        print("USHERB_TEST_ACCEL=" + accel, file=env)
