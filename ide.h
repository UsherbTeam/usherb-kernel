/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef USHERB_IDE_H
#define USHERB_IDE_H
int ide_transfer(int slave, unsigned lba, unsigned count, void *data, int write);
int ide_flush(int slave);
#endif
