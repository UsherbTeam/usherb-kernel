#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Run on the Linux host after extracting or moving a powered-off VM.
set -eu
export LC_ALL=C
unset CDPATH
cd -P -- "$(dirname -- "$0")"
iso=$PWD/install.iso
vm=Usherb.vmx
record=Usherb.iso-path

vm_error() { printf '%s\n' "$*" >&2; exit 1; }
check_vm_file() { [ -f "$1" ] && [ ! -L "$1" ] && [ -s "$1" ] || vm_error "Missing or unsafe $1"; }
check_vm_idle() {
    for f in ./*.lck ./*.vmss ./*.vmsn ./*-[0-9][0-9][0-9][0-9][0-9][0-9].vmdk; do
        if [ -e "$f" ] || [ -L "$f" ]; then
            vm_error "Power off the VM and close VMware. Locks and snapshots are not supported."
        fi
    done
}

check_vm_idle
case "$iso" in
    *'"'*|*'|'*|*[[:cntrl:]]*) vm_error 'Move the VM to a directory without quotes, pipes or control characters.' ;;
esac
for f in install.iso Usherb.vmx.in Usherb.vmdk Packages.vmdk Usherb-flat.vmdk Packages-flat.vmdk; do
    check_vm_file "$f"
done
[ "$(stat -c %s Usherb-flat.vmdk)" = 167772160 ] &&
[ "$(stat -c %s Packages-flat.vmdk)" = 68157440 ] || vm_error "Unexpected virtual disk size."

src=Usherb.vmx.in
previous=@INSTALL_ISO@
if [ -e "$vm" ] || [ -L "$vm" ] || [ -e "$record" ] || [ -L "$record" ]; then
    # Only update a local VMX created by a previous run of these scripts.
    check_vm_file "$vm"
    check_vm_file "$record"
    src=$vm
    previous=$(cat "$record")
else
    [ "$(head -c 18 Usherb-flat.vmdk)" = USHERB-VM-TARGET-1 ] ||
        vm_error "No managed VMX beside this disk. Restore your original configuration."
fi

tmp=$(mktemp -d ./.usherb-prepare.XXXXXXXX)
trap 'rm -f "$tmp/config" "$tmp/path"; rmdir "$tmp"' EXIT
# Pass paths literally via the environment, including spaces, non-ASCII,
# backslashes, ampersands and dollar signs. Do not reconnect a disabled CD.
NEW_ISO="$iso" OLD_ISO="$previous" awk '
BEGIN {
    expected[".encoding"] = "UTF-8"
    expected["ide0:0.filename"] = "Usherb.vmdk"
    expected["ide0:1.filename"] = "Packages.vmdk"
    expected["ide1:0.devicetype"] = "cdrom-image"
    expected["ide1:0.filename"] = ENVIRON["OLD_ISO"]
}
{
    key = $0
    sub(/[ \t]*=.*/, "", key)
    sub(/^[ \t]+/, "", key)
    key = tolower(key)
    if (key in expected) {
        value = $0
        sub(/^[^=]*=[ \t]*/, "", value)
        sub(/[ \t\r]+$/, "", value)
        if (++seen[key] != 1 || value != "\"" expected[key] "\"") exit 1
        if (key == "ide1:0.filename") {
            keyline = $0
            sub(/".*/, "", keyline)
            printf "%s\"%s\"%s\n", keyline, ENVIRON["NEW_ISO"], ($0 ~ /\r$/ ? "\r" : "")
            next
        }
    }
    print
}
END { for (key in expected) if (!seen[key]) exit 1 }
' "$src" > "$tmp/config" || vm_error "Unexpected VMX or a custom ISO. Configuration left unchanged."

if [ "$previous" != "$iso" ]; then
    printf '%s' "$iso" > "$tmp/path"
    check_vm_idle
    if [ "$src" = "$vm" ]; then
        mv -fT "$tmp/config" "$vm"
        mv -fT "$tmp/path" "$record"
    else
        mv -nT "$tmp/config" "$vm"
        [ ! -e "$tmp/config" ] || vm_error "VMX already exists."
        mv -nT "$tmp/path" "$record"
        [ ! -e "$tmp/path" ] || vm_error "ISO record already exists."
    fi
fi
printf '%s\n' 'Ready. Open Usherb.vmx in VMware Workstation.'
