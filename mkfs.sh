#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Create a fresh Usherb data disk, never overwrite a previous installation.
set -eu
if [ "$#" -ne 1 ] || [ -z "$1" ]; then
    echo "usage: $0 disk.img" >&2
    exit 2
fi
case $1 in
    /*) image=$1 ;;
    *)  image=./$1 ;;
esac
work=$(mktemp -d "$image.tmp.XXXXXXXX")
trap 'rm -rf "$work"' EXIT
trap 'exit 1' HUP INT TERM
root=$work/root
mkdir "$root"
for dir in bin boot dev etc home lib mnt opt proc root run sbin sys tmp usr/bin usr/lib var/log; do
    mkdir -p "$root/$dir"
done
chmod 1777 "$root/tmp"
chmod 700 "$root/root"
if [ "${NATIVE_DESKTOP:-0}" = 1 ]; then
    # The login installer only accepts this exact unprovisioned marker.
    printf '%s\n' '!Usherb-Setup-v1!' > "$root/etc/shadow"
    chmod 600 "$root/etc/shadow"
fi
cp "$(dirname "$0")/examples/pixels.py" "$root/root/pixels.py"
cat > "$root/etc/os-release" <<'EOF'
NAME="Usherb"
ID=usherb
PRETTY_NAME="Usherb Kernel"
EOF
cat > "$root/etc/motd" <<'EOF'
Welcome to Usherb. Type help for the built-in commands.
EOF
cat > "$root/root/README" <<'EOF'
This is a small persistent ext2 disk. Try ls / and cat /etc/os-release.
Keep text files within 1024 bytes. Only access the disk from one VM at a time.
EOF

# One block group, 256 inodes and linear directory entries with file types.
# Keep these parameters in sync with the geometry checks in fs_mount().
truncate -s 4M "$work/disk"
mke2fs -q -t ext2 -b 1024 -I 256 -N 256 -m 0 -r 1 -O none,filetype \
    -L USHERB_DATA -E lazy_itable_init=0,root_owner=0:0 -d "$root" "$work/disk"
# Atomic, fails if the destination already exists (including symlinks).
ln -T "$work/disk" "$image"
