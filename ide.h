/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef USHERB_IDE_H
#define USHERB_IDE_H
int ide_transfer(int slave, unsigned lba, unsigned count, void *data, int write);
int ide_flush(int slave);
int ide_bridge_key(unsigned char key[32]);
#ifdef NATIVE_DESKTOP
/* Secondary slave is read-only and separate from the desktop data volume. */
unsigned ide_native_sectors(void);
int ide_native_read(unsigned lba, unsigned count, void *data);
enum { HOME_V1_SECTORS = 1u << 22, HOME_V2_SECTORS = 1u << 24 };
/* Return the number of sectors only for a matching marker and geometry. */
int ide_home_probe(void);
int ide_home_transfer(unsigned lba, unsigned count, void *data, int write);
int ide_home_flush(void);
#endif
#ifdef USHERB_INSTALLER
_Noreturn void installer_main(void);
#ifdef NATIVE_DESKTOP
/* The first module is a 4 MiB RAM filesystem followed by the static
   installer ELF. The final MiB of the boot module arena is scratch. */
#define INSTALL_ELF_BASE  (200UL << 20)
#define INSTALL_ELF_LIMIT (3UL << 20)
int ide_prepare_enrollment(void);
int start_enrollment(void);
_Noreturn void installer_complete(int status);
#endif
/* 0 verified, -1 refused without writing, -2 failed during installation. */
int ide_install_prepared(void);
#endif
#endif
