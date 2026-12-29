/* SPDX-License-Identifier: GPL-2.0-only */
/* Optional SVGA 3 transport. Protocol references, Linux v6.12 vmwgfx,
 * device_include/svga_reg.h (SVGACBHeader, SVGADCCmdStartStop),
 * vmwgfx_drv.[ch] (BAR layout and u32 MMIO), vmwgfx_cmdbuf.c
 * (inline command buffer and HIGH before LOW) and vmwgfx_cmd.c.
 * Copyright 1998-2021 VMware, Inc.
 * Copyright 2009-2023 and 2015-2023 VMware, Inc., Palo Alto, CA., USA.
 * Copyright (c) 2009-2024 Broadcom. All Rights Reserved. The term
 * “Broadcom” refers to Broadcom Inc. and/or its subsidiaries.
 * Protocol definitions used under the GPLv2 option.
 *
 * One statically pinned, supervisor-only identity-mapped page, polling
 * without interrupts. Never submit guest application memory, guest-chosen
 * packet bytes or a second request while the host may still own the page.
 * Timeout or any terminal error retires this page until a cold restart. */
#if !defined(NATIVE_DESKTOP) && !defined(USHERB_SVGA_TEST)
#error "Experimental SVGA 3 needs the Native supervisor identity mapping"
#endif
#include "rtl8139.h"
#include "string.h"

#define CB_ID_3 0x90000003u
enum {
    CB_TRACES = 45, CB_LOW = 48, CB_HIGH = 49, CB_FENCE = 69,
    CB_CAP_COMMAND_BUFFERS = 0x01000000, CB_CAP_GBO = 0x08000000,
    CB_CAP_TRACES = 0x00200000, CB_CONTEXT_DEVICE = 63,
    CB_CMD_START_STOP = 1, CB_CMD_FENCE = 30, CB_NO_IRQ = 1,
    CB_STATUS_COMPLETE = 1, CB_MAX_WAIT_MS = 250
};

struct cb_header {
    volatile uint32_t status, error_offset;
    uint64_t id;
    uint32_t flags, length;
    uint64_t physical;
    uint32_t offset, dx_context, reserved[6];
};
struct cb_page {
    struct cb_header header;
    uint32_t words[(PAGE - 64) / 4];
};
_Static_assert(sizeof(struct cb_header) == 64 &&
               offsetof(struct cb_header, physical) == 24 &&
               offsetof(struct cb_header, reserved) == 40 &&
               sizeof(struct cb_page) == PAGE, "SVGA 3 command layout");

static _Alignas(4096) struct cb_page cb_dma;
static int cb_candidate, cb_rejected, cb_live, cb_started, cb_dead;
static unsigned long cb_begin_ms;
static uint32_t cb_expected, cb_saved_traces;
static uint64_t cb_id;

/* No sizing writes, device enables or DMA permission changes. Only
 * firmware-assigned 32-bit addresses above this kernel's low RAM layout.
 * The upper half of a 64-bit BAR must already be zero. */
static uintptr_t cb_bar(unsigned address, unsigned offset)
{
    uint32_t bar = pci_read(address, offset);
    if ((bar & 3) || ((bar & 4) && pci_read(address, offset + 4))) return 0;
    if (offset == 0x10 && (bar & 8)) return 0;
    uintptr_t base = bar & ~15u;
    return base >= 0xc0000000UL && base < 0xfec00000UL ? base : 0;
}

static int cb_discover(unsigned address)
{
    if (cb_rejected || cb_dead || (pci_read(address, 8) >> 16) != 0x0300 ||
        (pci_read(address, 12) & 0x007f0000u)) return -1;
    uint16_t command = pci_read(address, 4);
    if (command == UINT16_MAX || (command & 6) != 6) return -1;
    uintptr_t mmio = cb_bar(address, 0x10), video = cb_bar(address, 0x18);
    if (!mmio || !video || (mmio & (PAGE - 1)) || (video & (FB_WINDOW - 1)) ||
        video + FB_WINDOW > 0xfec00000UL || mmio + PAGE > 0xfec00000UL ||
        (video < mmio + PAGE && mmio < video + FB_WINDOW)) return -1;
    /* display.c must validate the single MMIO page before mapping VRAM.
       The existing FIFO window is unused on this adapter. */
    device = (struct svga_info){video, mmio, PAGE, FB_WINDOW};
    cb_candidate = 1;
    return 0;
}

static int cb_capable(uint32_t caps)
{
    /* vmw_cmd_supported also recognizes CMD_BUFFERS_2. The actual
       inline manager vmw_cmdbuf_man_create requires COMMAND_BUFFERS. */
    return caps != UINT32_MAX && (caps & CB_CAP_GBO) && (caps & CB_CAP_COMMAND_BUFFERS);
}

/* The caller has mapped only BAR0. It will remove the mapping on failure.
   No register access at all for the normal SVGA II driver. */
int svga_verify_registers(volatile uint32_t *mapping)
{
    if (port) return 0;
    if (!cb_candidate || cb_rejected || cb_regs || !mapping ||
        ((uintptr_t)mapping & (PAGE - 1))) return -1;
    cb_regs = mapping;
    uint32_t old_id = reg(ID);
    if (old_id < 0x90000000u || old_id > CB_ID_3 || reg(ENABLE) || reg(CONFIG_DONE))
        goto reject;
    if (old_id != CB_ID_3) set(ID, CB_ID_3);
    if (reg(ID) != CB_ID_3 || !cb_capable(reg(CAPS))) goto restore;
    uint32_t video = reg(VRAM_SIZE), max_w = reg(MAX_WIDTH), max_h = reg(MAX_HEIGHT);
    if (video < FB_WINDOW || device.vram + video > 0xfec00000UL ||
        (device.vram < device.fifo + PAGE && device.fifo < device.vram + video) ||
        max_w < FB_WIDTH || max_h < FB_HEIGHT || max_w == UINT32_MAX || max_h == UINT32_MAX)
        goto restore;
    device.vram_bytes = video;
    console_write("SVGA 3 experimental MMIO verified. No frames submitted yet.\n");
    return 0;

restore:
    if (old_id != CB_ID_3) set(ID, old_id);
reject:
    cb_rejected = 1;
    cb_candidate = 0;
    cb_regs = NULL;
    device = (struct svga_info){0};
    console_write("SVGA 3 experimental MMIO rejected. Display unavailable.\n");
    return -1;
}

static int cb_failure(int error)
{
    if (!cb_dead)
        console_write("SVGA 3 command or fence failed. Queue disabled until reboot.\n");
    cb_dead = 1;
    running = 0;
    return error;
}

static uint32_t cb_next_fence(void)
{
    uint32_t next_value = reg(CB_FENCE) + 1;
    return next_value ? next_value : 1;
}

/* Return 1 when idle, 0 if work remains, a negative errno on quarantine.
   Completion of the descriptor alone does not prove that the last
   SVGA_CMD_FENCE reached the device's register. */
static int cb_poll(void)
{
    if (cb_dead) return -5;
    if (!pending) return 1;
    uint32_t status = cb_dma.header.status;
    if (status && status != CB_STATUS_COMPLETE) return cb_failure(-5);
    if (status == CB_STATUS_COMPLETE && (!cb_expected || reg(CB_FENCE) == cb_expected)) {
        __asm__ volatile ("mfence" ::: "memory");
        pending = 0;
        return 1;
    }
    if (net_millis() - cb_begin_ms >= CB_MAX_WAIT_MS) return cb_failure(-110);
    return 0;
}

static int cb_wait(void)
{
    for (unsigned i = 0; i < (1u << 22); ++i) {
        int state = cb_poll();
        if (state) return state < 0 ? state : 0;
        __asm__ volatile ("pause");
    }
    return cb_failure(-110);
}

static int cb_send(const uint32_t *words, unsigned count, uint32_t fence)
{
    if (!cb_live || cb_dead || pending || !words || count > sizeof cb_dma.words / 4)
        return -5;
    if (fence) {
        if (!cb_started || count < 2 || words[count-2] != CB_CMD_FENCE ||
            words[count-1] != fence || reg(CB_FENCE) == fence) return -5;
    } else if (count != 3 || words[0] != CB_CMD_START_STOP || words[1] > 1 ||
               words[2] != 0 || (int)words[1] == cb_started) return -5;
    uintptr_t address = (uintptr_t)&cb_dma;
#ifndef USHERB_SVGA_TEST
    /* link.ld, boot.S: only the supervisor .bss at [500,504) MiB
       is eligible. Reject any future move outside the identity map. */
    if (address < (500UL << 20) || address > (504UL << 20) - PAGE ||
        (address & (PAGE - 1))) return cb_failure(-5);
#endif
    if (reg(ID) != CB_ID_3 || !cb_capable(reg(CAPS)) ||
        reg(CONFIG_DONE) != 1 || !(reg(ENABLE) & 1)) return cb_failure(-5);
    memset(&cb_dma, 0, sizeof cb_dma);
    cb_dma.header.id = ++cb_id;
    cb_dma.header.flags = CB_NO_IRQ;
    cb_dma.header.length = count * 4;
    cb_dma.header.physical = (uintptr_t)cb_dma.words;
    memcpy(cb_dma.words, words, count * 4);
    cb_expected = fence;
    cb_begin_ms = net_millis();
    pending = 1;
    __asm__ volatile ("mfence" ::: "memory");
    set(CB_HIGH, (uint32_t)(address >> 32));
    set(CB_LOW, (uint32_t)address | (fence ? 0u : CB_CONTEXT_DEVICE));
    return 0;
}

static int cb_device(int enable)
{
    const uint32_t command[] = {CB_CMD_START_STOP, (unsigned)enable, 0};
    int rc = cb_send(command, 3, 0);
    if (!rc) rc = cb_wait();
    if (!rc) cb_started = enable;
    return rc;
}

static int cb_issue(const uint32_t *batch, unsigned bytes, uint32_t fence)
{
    if (!fence || (bytes & 3)) return -5;
    int rc = cb_send(batch, bytes / 4, fence);
    return rc ? rc : cb_wait();
}

/* Called by display_refresh on a scheduler tick. Poll only once.
   A busy page leaves the complete damage list with the caller. */
static int cb_update(const uint32_t *commands, unsigned words)
{
    if (cb_poll() != 1 || words > 5 * SVGA_MAX_RECTS) return 0;
    uint32_t batch[5 * SVGA_MAX_RECTS + 2];
    uint32_t sequence = cb_next_fence();
    memcpy(batch, commands, words * 4);
    batch[words] = CB_CMD_FENCE;
    batch[words+1] = sequence;
    if (cb_send(batch, words + 2, sequence)) return 0;
    return cb_poll() >= 0;
}

static void cb_disable(void)
{
    if (!cb_live) return;
    if (!cb_dead && !pending && cb_started) (void)cb_device(0);
    if (reg(ID) == CB_ID_3) {
        set(CONFIG_DONE, 0);
        set(ENABLE, 0);
        if (reg(CAPS) & CB_CAP_TRACES) set(CB_TRACES, cb_saved_traces);
    }
    running = cb_live = 0;
}

static int valid_mode(unsigned width, unsigned height);

static int cb_enter(volatile uint32_t *mapping, unsigned width, unsigned height)
{
    if (!cb_regs || mapping != cb_regs || cb_dead || cb_live || pending ||
        !svga_supports(width, height) || reg(ID) != CB_ID_3 || reg(ENABLE) ||
        reg(CONFIG_DONE) || !cb_capable(reg(CAPS)) || reg(VRAM_SIZE) != device.vram_bytes)
        return -1;
    cb_live = 1;
    if (reg(CAPS) & CB_CAP_TRACES) {
        cb_saved_traces = reg(CB_TRACES);
        set(CB_TRACES, 0);
    }
    set(WIDTH, width);
    set(HEIGHT, height);
    set(BPP, 32);
    set(ENABLE, 1);
    set(CONFIG_DONE, 1);
    if (!valid_mode(width, height) || cb_device(1)) goto fail;
    /* An explicit fence handshake must succeed before the mode is usable. */
    uint32_t test[] = {CB_CMD_FENCE, cb_next_fence()};
    if (cb_issue(test, sizeof test, test[1])) goto fail;
    mode_width = width;
    mode_height = height;
    running = 1;
    return 0;
fail:
    cb_disable();
    return -1;
}
