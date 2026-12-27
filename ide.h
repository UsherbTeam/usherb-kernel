/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef USHERB_IDE_H
#define USHERB_IDE_H
int ide_transfer(int slave, unsigned lba, unsigned count, void *data, int write);
int ide_flush(int slave);
int ide_bridge_key(unsigned char key[32]);
#ifdef USHERB_INSTALLER
_Noreturn void installer_main(void);
/* 0 verified, -1 refused without writing, -2 failed during installation. */
int ide_install_prepared(void);
#endif
#endif
