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

static _Noreturn void cancelled(void)
{
    console_write("Cancelled. No changes made.\n");
    machine_halt();
}

static _Noreturn void result(int rc)
{
    if (rc == 0)
#ifdef NATIVE_DESKTOP
        console_write("Power off Install.vmx completely.\n"
                      "Then open Usherb.vmx in this same folder to sign in.\n"
                      "Installation complete.\n");
#else
        console_write("Power off the VM, disconnect the installation CD,\n"
                      "then start the VM from IDE 0:0.\n"
                      "Installation complete.\n");
#endif
    else if (rc == -1)
        console_write("Disk refused. No changes made.\n");
    else
        console_write("Installation failed. Disk may be incomplete.\n");
    machine_halt();
}

#ifdef NATIVE_DESKTOP
_Noreturn void installer_complete(int status)
{
    /* Only a clean PID 1 exit can authorize revalidation. A signal, an
       interrupted setup or even a failed final readback must abort. */
    if (status) cancelled();
    console_write("Rechecking the accounts, images and entire target disk...\n");
    result(ide_install_prepared());
}
#endif

_Noreturn void installer_main(void)
{
    console_write("Usherb BIOS installer\n\n"
#ifdef NATIVE_DESKTOP
                  "Native setup uses only the blank disk from this download.\n"
                  "Create your username and both passwords before writing to disk.\n\n"
#endif
                  "Target: prepared 160 MiB virtual disk on IDE 0:0 only.\n"
                  "Installation writes the boot image and a new ext2 filesystem.\n\n"
                  "1. Install Usherb\n"
                  "2. Cancel\n\n");
    if (!answer("Select [1/2]: ", "1") ||
        !answer("Type INSTALL to continue: ", "INSTALL")) cancelled();

    console_write("Checking the images and the entire target disk...\n");
#ifdef NATIVE_DESKTOP
    if (ide_prepare_enrollment()) result(-1);
    /* Success enters PID 1. Its exit path calls installer_complete(). */
    (void)start_enrollment();
    cancelled();
#else
    result(ide_install_prepared());
#endif
}
