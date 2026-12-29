/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef USHERB_DESKTOP_H
#define USHERB_DESKTOP_H
/* Private x86-64 ABI for a single irreversible session transition.
 * No numeric identity is supplied by the calling program. */
#define USHERB_ENTER_DESKTOP 0x55534455
/* Same irreversible transition, preserving just a validated YDE channel. */
#define USHERB_ENTER_WINDOW 0x55534456
/* Opt in after dropping privileges. Inherited across fork and exec. */
#define USHERB_PRIVATE_TMP  0x55534457
/* Irreversibly start a local, unprivileged physical console session. */
#define USHERB_ENTER_CONSOLE 0x55534459
/* Same Linux UID, separate kernel security domain. Only the local
   console or root can make a one-way transition. Restricted programs
   cannot elect themselves members or reopen the physical console. */
#define USHERB_ENTER_STEAM        0x5553445a
#define USHERB_ENTER_STEAM_WINDOW 0x5553445b
#define USHERB_IS_STEAM           0x5553445c
#define USHERB_STEAMRT_INSTALLED  0x5553445d
/* Further irrevocable drop for a game launched by an isolated Steam tool. */
#define USHERB_ENTER_GAME         0x5553445e
#define USHERB_IS_GAME            0x5553445f
/* The trusted local launcher may start an independent game surface.
   A Steam child cannot use this to retain its client's IPC or window. */
#define USHERB_ENTER_GAME_WINDOW  0x55534460
/* An approved, single-file Win64 program may request a new GAME window.
   Only the local seat can authorize a digest and accept a window.
   The client supplies neither the new input channel nor a command line. */
#define USHERB_PLAY_APPROVE       0x55534461
#define USHERB_PLAY_OFFER         0x55534462
#define USHERB_PLAY_PENDING       0x55534463
#define USHERB_ENTER_PLAY_WINDOW  0x55534464
#define USHERB_PLAY_STATUS        0x55534465
/* Positive generation:AppID value. Accept that same 64-bit ticket as
   argument three to ENTER_PLAY_WINDOW to avoid a stale confirmation. */
#define USHERB_PLAY_PREVIEW       0x55534466
/* A folder approval covers the entry point and every relative path and
   file in one canonical snapshot. Single-PE approvals stay distinct. */
#define USHERB_PLAY_APPROVE_FOLDER 0x55534467
#define USHERB_PLAY_IS_FOLDER      0x55534468
/* Offline is the default even for legacy launchers. Only the local seat
   can grant the requested application and digest external connectivity. */
#define USHERB_PLAY_APPROVE_NET    0x55534469
#define USHERB_PLAY_NETWORK        0x5553446a
/* Local seat only. Prepare the approved game's private copy of Valve's
 * installed runtime. No game may use this call to choose its AppID. */
#define USHERB_RUNTIME_STAGE      0x5553446b
#define USHERB_STAGE_SEND          1
#define USHERB_STAGE_RECEIVE       2
#define USHERB_STAGE_CHECK         3
#define USHERB_PLAY_EXE_MAX        (16u * 1024u * 1024u)
#define USHERB_PLAY_MAX            (64u * 1024u * 1024u)
#define USHERB_PLAY_PAYLOAD       5
#define USHERB_PLAY_DONE          256
#define USHERB_WINDOW_BYTES (12 + 800 * 600 * 4)
/* The X bridge adds one fixed-size cursor sprite after the normal frame.
   The original handoff stays byte-identical for Wayland and SVGA. */
#define USHERB_XWINDOW_BYTES (USHERB_WINDOW_BYTES + 5 * 4 + 64 * 64 * 4)
#define DESKTOP_UID 1000
#define DESKTOP_HOME "/home/guest"
#define DESKTOP_TMP "/tmp/guest"
#define STEAM_IPC_OWNER 65536 /* Not a Linux ID. Internal object key. */
#define GAME_IPC_OWNER 65537
#define GAME_HOME "/home/games"
#define GAME_TMP "/tmp/games"
#define GAME_RUN_STORE GAME_TMP "/.xdg-runtime"
#define STEAM_HOME "/home/steam"
#define STEAM_TMP "/tmp/steam"
#define STEAM_RUN_STORE STEAM_TMP "/.xdg-runtime"
#define STEAM_PROFILE_ROOT STEAM_HOME "/.local/share/Steam"
#define STEAM_PROFILE_TOOL STEAM_PROFILE_ROOT "/steamrt64/pv-runtime/steam-runtime-steamrt/" \
                           "pressure-vessel/libexec/steam-runtime-tools-0/srt-client-container"
#define DESKTOP_RUN "/run/user/1000"
#define DESKTOP_RUN_STORE DESKTOP_TMP "/.xdg-runtime"
#endif
