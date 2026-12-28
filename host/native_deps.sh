#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Used on the disposable Ubuntu 24.04 image builder, never on a user's PC.
set -euo pipefail
sudo dpkg --add-architecture i386
key=$(mktemp)
trap 'rm -f "$key"' EXIT
curl -fsSL --retry 3 https://packages.mozilla.org/apt/repo-signing-key.gpg > "$key"
fingerprint=35BAA0B33E9EB396F59CA838C0BA5CE6DC6315A3
test "$(gpg --batch --show-keys --with-colons "$key" | awk -F: '$1=="pub"{nextkey=1} nextkey && $1=="fpr"{print $10; nextkey=0}')" = "$fingerprint"
gpg --dearmor < "$key" | sudo tee /etc/apt/keyrings/usherb-mozilla.gpg >/dev/null
echo 'deb [arch=amd64 signed-by=/etc/apt/keyrings/usherb-mozilla.gpg] https://packages.mozilla.org/apt mozilla main' |
  sudo tee /etc/apt/sources.list.d/usherb-mozilla.list
printf 'Package: firefox\nPin: origin packages.mozilla.org\nPin-Priority: 1001\n' |
  sudo tee /etc/apt/preferences.d/usherb-mozilla
sudo sed -i 's/^Types: deb$/Types: deb deb-src/' /etc/apt/sources.list.d/ubuntu.sources
# A mirror can rotate Packages between the signed Release and index requests.
# APT's per-file retries don't cover that case. Fetch a complete new set of
# signed indexes and require success before installing anything.
apt_options=(-o Acquire::Retries=3 -o Acquire::http::Timeout=25 -o Acquire::https::Timeout=25)
for delay in 0 15 45 90; do
  if (( delay )); then
    echo "Retrying signed distribution metadata in $delay seconds" >&2
    sleep "$delay"
  fi
  if sudo apt-get "${apt_options[@]}" -o APT::Update::Error-Mode=any update -qq; then
    break
  elif (( delay == 90 )); then
    exit 1
  fi
done
apt-cache policy firefox
sudo apt-get "${apt_options[@]}" install -y --no-install-recommends acl build-essential gcc-multilib locales ca-certificates libssl-dev libarchive-dev imagemagick libc6-i386 libc6-dev-i386 pkg-config qtbase5-private-dev qt5-qmake \
  libutempter0 libkf5pty-dev libkf5coreaddons-dev qtbase5-dev qt6-base-dev qt6-qpa-plugins zlib1g-dev libpng-dev libwayland-dev libwayland-bin wayland-protocols \
  xorriso e2fsprogs qemu-system-x86 qemu-utils seabios grub-pc-bin grub-common mtools bash-static curl zstd \
  libfreetype-dev fonts-dejavu-core xkb-data libxkbcommon0 adwaita-icon-theme breeze-icon-theme librsvg2-bin dolphin kate konsole firefox libgtk-3-0t64 libasound2t64 libdbus-glib-1-2
# Both ELF classes from the same signed Ubuntu release.
runtime=(libstdc++6 libgcc-s1 libatomic1 zlib1g libx11-6 libxext6 libxfixes3
         libxrandr2 libxi6 libxrender1 libxss1 libxcursor1 libxtst6 libxinerama1
         libxxf86vm1 libxcb1 libdbus-1-3 libgl1 libegl1 libasound2t64 libpulse0
         libfontconfig1 libfreetype6 libudev1 libcurl4t64 libvulkan1 libsdl2-2.0-0
         libice6 libsm6 libx11-xcb1 libxcb-res0 libopenal1 libgtk2.0-0t64
         libglx-mesa0 libegl-mesa0 libgl1-mesa-dri)
# Some i386 packages are no longer published for every Ubuntu release.
# Never substitute a package from another distribution or ELF class.
media=(libnm0 libpipewire-0.3-0t64)
for library in "${media[@]}"; do
  candidate=$(LC_ALL=C apt-cache policy "$library:i386" | awk '/Candidate:/ {print $2}')
  if [[ -n "$candidate" && "$candidate" != '(none)' ]]; then
    media+=("$library:i386")
  else
    echo "::warning::No i386 candidate for $library in this release"
  fi
done
sudo apt-get "${apt_options[@]}" install -y --no-install-recommends \
  gcc-mingw-w64-x86-64 git autoconf flex bison perl coreutils util-linux dbus-bin dbus-daemon libcrypt-dev python3.12 libpython3.12-stdlib bubblewrap findutils diffutils sed grep tar xz-utils gzip bzip2 mesa-utils \
  libxft2 libcap2 libseccomp2 libelf1t64 debianutils file "${media[@]}" \
  libibus-1.0-5 xvfb x11-apps xfonts-base libegl-dev libgles-dev x11-xkb-utils libx11-dev libxtst-dev libxdamage-dev libnss3 libnspr4 libgbm1 libdrm2 \
  libcups2t64 libxcomposite1 libxdamage1 libatspi2.0-0t64 libatk-bridge2.0-0t64 \
  "${runtime[@]}" "${runtime[@]/%/:i386}"
test -x /usr/lib/firefox/firefox
dpkg-query -W firefox kate dolphin konsole

# Probe the actual QEMU accelerator on ephemeral Actions machines. Only
# grant the current runner access, never change self-hosted device ACLs.
if [[ ${GITHUB_ACTIONS:-} == true && -n ${GITHUB_ENV:-} ]]; then
  accel=tcg
  if [[ -c /dev/kvm ]]; then
    if [[ ${RUNNER_ENVIRONMENT:-} == github-hosted && ( ! -r /dev/kvm || ! -w /dev/kvm ) ]]; then
      sudo setfacl -m "u:$(id -u):rw" /dev/kvm || echo "KVM access unavailable"
    fi
    if timeout 10s qemu-system-x86_64 -machine pc,vmport=off -accel kvm \
        -cpu host,+rdrand,enforce -m 128M -nodefaults -display none -S -monitor stdio <<<quit; then
      accel=kvm
    fi
  fi
  echo "Native test accelerator: $accel"
  echo "USHERB_TEST_ACCEL=$accel" >> "$GITHUB_ENV"
fi
