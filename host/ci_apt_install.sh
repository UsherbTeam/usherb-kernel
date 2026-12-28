#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# CI only. GitHub-hosted APT mirrors can stall partway through a group of
# packages despite per-request timeouts. Bound the fetch, never dpkg.
set -euo pipefail
opts=(-o Acquire::http::Timeout=25 -o Acquire::https::Timeout=25
      -o Acquire::Retries=2 --no-install-recommends --yes)
for attempt in 1 2 3; do
    if sudo timeout --kill-after=20s 180s apt-get "${opts[@]}" --download-only install "$@"; then
        # The same signed indexes and checked .debs are used for installation.
        sudo apt-get "${opts[@]}" --no-download install "$@"
        exit 0
    fi
    if (( attempt == 3 )); then
        echo "Package download failed after three bounded attempts" >&2
        exit 1
    fi
    echo "Retrying the remaining downloads without HTTP pipelining" >&2
    opts+=(-o Acquire::http::Pipeline-Depth=0)
done
