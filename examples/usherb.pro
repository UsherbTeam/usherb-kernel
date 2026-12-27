# SPDX-License-Identifier: GPL-2.0-only
# Build against the same Ubuntu Qt5 package revision used by the guest.
TEMPLATE = lib
TARGET = qusherb
CONFIG += plugin c++17
QT += core-private gui-private eventdispatcher_support-private \
      fontdatabase_support-private fb_support-private
QMAKE_LFLAGS += -Wl,--no-undefined
SOURCES += usherb.cpp
DISTFILES += usherb.json
