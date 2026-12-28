#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# CI only. GitHub-hosted APT mirrors can stall partway through a group of
# packages despite per-request timeouts. Bound the fetch, never dpkg.
set -euo pipefail
opts=(-o Acquire::http::Timeout=25 -o Acquire::https::Timeout=25
      -o Acquire::Retries=2)
mirrors=/etc/apt/apt-mirrors.txt
saved=
mode=install
deadline=150
case "${1:-}" in
    --source-download) mode=source; shift ;;
    --deb-download) mode=download; deadline=75; shift ;;
    --index) mode=index; deadline=120; shift ;;
    *) opts+=(--no-install-recommends --yes) ;;
esac
if [[ $mode == index ]]; then
    (( $# == 0 )) || exit 2
else
    (( $# > 0 )) || exit 2
fi
# Only GitHub's disposable Ubuntu runners can change their mirror list.
# A job-local marker remembers a failed transport between independent
# package sets, without leaving any change in /etc/apt after this command.
marker=
if [[ ${GITHUB_ACTIONS:-} == true && ${RUNNER_ENVIRONMENT:-} == github-hosted &&
      -n ${RUNNER_TEMP:-} && -d ${RUNNER_TEMP:-} && -f $mirrors && ! -L $mirrors ]] &&
      grep -q 'azure.archive.ubuntu.com' "$mirrors"; then
    marker=$RUNNER_TEMP/usherb-archive-preferred
fi
use_archive() {
    local backup
    backup=$(mktemp)
    cp -- "$mirrors" "$backup"
    saved=$backup
    echo "Using the official Ubuntu archive for this transfer" >&2
    echo "https://archive.ubuntu.com/ubuntu/" | sudo tee "$mirrors" >/dev/null
}
restore_mirrors() {
    if [[ -n "$saved" ]]; then
        sudo cp -- "$saved" "$mirrors"
        rm -f -- "$saved"
    fi
}
trap restore_mirrors EXIT
if [[ -n $marker && -f $marker ]]; then use_archive; fi
for attempt in 1 2 3; do
    if [[ $mode == index ]]; then
        # Reject stale/partial indexes. Only downloads have a process
        # timeout, not installation or configuration of any package.
        if sudo timeout --kill-after=15s "${deadline}s" apt-get "${opts[@]}" \
                -o APT::Update::Error-Mode=any update -qq; then
            exit 0
        fi
    elif [[ $mode == source || $mode == download ]]; then
        # Never pass a partial source or .deb to the packaging step.
        staging=$(mktemp -d ./.apt-fetch-XXXXXXXX)
        args=(download)
        if [[ $mode == source ]]; then args=(source --only-source --download-only); fi
        if (cd "$staging" && timeout --kill-after=20s "${deadline}s" \
                apt-get "${opts[@]}" "${args[@]}" "$@"); then
            mv -- "$staging"/* .
            rmdir -- "$staging"
            exit 0
        fi
        rm -rf -- "$staging"
    elif sudo timeout --kill-after=20s "${deadline}s" apt-get "${opts[@]}" --download-only install "$@"; then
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
    if [[ -n $marker && -z $saved ]]; then
        use_archive
        touch -- "$marker"
    elif [[ -n $saved ]]; then
        # A mirror switch is not a permanent preference. If the archive
        # fails as well, retry the original configuration once.
        restore_mirrors
        saved=
        rm -f -- "$marker"
    else
        echo "Retrying remaining downloads without HTTP pipelining" >&2
        opts+=(-o Acquire::http::Pipeline-Depth=0 -o Acquire::https::Pipeline-Depth=0)
    fi
    if [[ $mode == index ]]; then sleep "$((5 * attempt))"; fi
done
