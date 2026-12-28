#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Isolated test of the unprivileged download path. No network or root.
set -euo pipefail
script=$PWD/host/ci_apt_install.sh
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
cd "$work"
unset GITHUB_ACTIONS RUNNER_ENVIRONMENT
export PATH="$work:$PATH" ledger="$work/ledger"
cat > apt-get <<'STUB'
#!/bin/bash
set -eu
echo "$*" >> "$ledger"
case " $* " in
  *" download example:amd64=1 "*)
    if [[ $(wc -l < "$ledger") == 1 ]]; then
        echo 'unverified' > unfinished.deb
        exit 1
    fi
    echo 'ok' > result.deb ;;
  *" source --only-source --download-only example=1 "*)
    echo 'ok' > example.dsc ;;
  *) echo 'unverified' > rejected.deb; exit 1 ;;
esac
STUB
chmod +x apt-get
bash "$script" --deb-download example:amd64=1
test ! -e unfinished.deb
test "$(cat result.deb)" = ok
test "$(wc -l < ledger)" = 2
bash "$script" --source-download example=1
test "$(cat example.dsc)" = ok
if bash "$script" --deb-download missing:amd64=1; then exit 1; fi
test "$(wc -l < ledger)" = 6
test ! -e rejected.deb
test -z "$(find . -name '.apt-fetch-*' -print -quit)"
echo 'Bounded source and binary downloads discard failed attempts'
