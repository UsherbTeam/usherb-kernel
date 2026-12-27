// SPDX-License-Identifier: GPL-2.0-only
// Default preferences for a single-vCPU, IPv4-only guest. Users can
// override these. Do not modify the Firefox profile or trust settings.
pref("network.http.http3.enable", false);
pref("network.dns.disableIPv6", true);
pref("network.dns.disablePrefetch", true);
pref("network.prefetch-next", false);
pref("network.http.speculative-parallel-limit", 0);
pref("dom.ipc.processPrelaunch.enabled", false);
pref("browser.newtab.preload", false);
