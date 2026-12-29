/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef USHERB_STEAM_STATUS_H
#define USHERB_STEAM_STATUS_H
#include "../desktop.h"
#define STEAM_USER_ROOT STEAM_PROFILE_ROOT
#define STEAMRT_CLIENT_CONTAINER STEAM_PROFILE_TOOL
/* Exit statuses for failures identified by the guest's own launcher. */
enum {
    US_STEAM_OFFLINE = 201, US_STEAM_DNS = 202, US_STEAM_CONNECT = 203,
    US_STEAM_VERSION = 204, US_STEAM_HASH = 205,
};
#endif
