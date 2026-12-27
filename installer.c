/* SPDX-License-Identifier: GPL-2.0-only */
#include "ide.h"
#include "kernel.h"
#include <string.h>

static int answer(const char *prompt, const char *expected)
{
    char line[16];
    console_write(prompt);
    int n = tty_read(line, sizeof line);
    size_t len = strlen(expected);
    return n == (int)len + 1 && line[len] == '\n' && !memcmp(line, expected, len);
}

_Noreturn void installer_main(void)
{
    console_write("Usherb BIOS installer\n\n"
                  "Target: prepared 160 MiB virtual disk on IDE 0:0 only.\n"
                  "Installation writes the boot image and a new ext2 filesystem.\n\n"
                  "1. Install Usherb\n"
                  "2. Cancel\n\n");
    if (!answer("Select [1/2]: ", "1") ||
        !answer("Type INSTALL to continue: ", "INSTALL")) {
        console_write("Cancelled. No changes made.\n");
        machine_halt();
    }

    console_write("Checking the images and the entire target disk...\n");
    int rc = ide_install_prepared();
    if (rc == 0)
        console_write("Power off the VM, disconnect the installation CD,\n"
                      "then start the VM from IDE 0:0.\n"
                      "Installation complete.\n");
    else if (rc == -1)
        console_write("Disk refused. No changes made.\n");
    else
        console_write("Installation failed. Disk may be incomplete.\n");
    machine_halt();
}
