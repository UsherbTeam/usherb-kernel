#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# CI only. GitHub-hosted APT mirrors can stall partway through a group of
# packages despite per-request timeouts. Bound the fetch, never dpkg.
set -euo pipefail
opts=(-o Acquire::http::Timeout=25 -o Acquire::https::Timeout=25
      -o Acquire::Retries=2)
mirrors=/etc/apt/apt-mirrors.txt
saved=
source_mode=0
if [[ ${1:-} == --source-download ]]; then
    source_mode=1
    shift
    (( $# )) || exit 2
else
    opts+=(--no-install-recommends --yes)
fi
restore_mirrors() {
    if [[ -n "$saved" ]]; then
        sudo cp -- "$saved" "$mirrors"
        rm -f -- "$saved"
    fi
}
trap restore_mirrors EXIT
for attempt in 1 2 3; do
    if (( source_mode )); then
        # A tarball transfer can stall too. Keep each attempt private so
        # no partial source file can satisfy a retry or enter the artifact.
        staging=$(mktemp -d ./.apt-source-XXXXXXXX)
        if (cd "$staging" && timeout --kill-after=20s 150s \
                apt-get "${opts[@]}" source --only-source --download-only "$@"); then
            mv -- "$staging"/* .
            rmdir -- "$staging"
            exit 0
        fi
        rm -rf -- "$staging"
    elif sudo timeout --kill-after=20s 150s apt-get "${opts[@]}" --download-only install "$@"; then
        # The same signed indexes and checked .debs are used for installation.
        sudo apt-get "${opts[@]}" --no-download install "$@"
        exit 0
    fi
    if (( attempt == 3 )); then
        echo "Package download failed after three bounded attempts" >&2
        exit 1
    fi
    # The Azure mirror can deliver a few bytes every 20s without ever
    # reaching the HTTP timeout. Reuse the runner's signed Ubuntu indexes
    # and completed downloads. Change only the mirror transport for this
    # job, never the distribution, keyring or package hashes.
    if [[ ${GITHUB_ACTIONS:-} == true && ${RUNNER_ENVIRONMENT:-} == github-hosted &&
          -f "$mirrors" && ! -L "$mirrors" ]] &&
          grep -q 'azure.archive.ubuntu.com' "$mirrors"; then
        file=$(mktemp)
        cp -- "$mirrors" "$file"
        saved=$file
        echo "Retrying remaining packages via the official Ubuntu archive" >&2
        echo "https://archive.ubuntu.com/ubuntu/" | sudo tee "$mirrors" >/dev/null
    else
        echo "Retrying remaining downloads without HTTP pipelining" >&2
        opts+=(-o Acquire::http::Pipeline-Depth=0 -o Acquire::https::Pipeline-Depth=0)
    fi
done
