# SPDX-License-Identifier: GPL-2.0-only
# Cache the signed Arch packages, but only install an application when requested.
FROM archlinux:base
RUN pacman -Syu --noconfirm --needed archlinux-keyring python python-xlib xorg-server-xvfb xorg-xkbcomp xkeyboard-config dbus ttf-dejavu \
 && pacman -Sw --noconfirm --needed dolphin kate konsole firefox python-pyqt6 mousepad galculator xterm geany \
 && useradd --create-home --uid 1000 desktop \
 && install -d -o 1000 -g 1000 -m 0700 /home/desktop/Documents
ARG EXTRA=""
RUN if [ -n "$EXTRA" ]; then pacman -Sw --noconfirm --needed $EXTRA; fi
COPY desktop.py /opt/usherb/desktop.py
ENV LANG=C.UTF-8 HOME=/home/desktop DISPLAY=:47 XDG_RUNTIME_DIR=/tmp/session \
    QT_QPA_PLATFORM=xcb QT_X11_NO_MITSHM=1 GDK_BACKEND=x11 LIBGL_ALWAYS_SOFTWARE=1
