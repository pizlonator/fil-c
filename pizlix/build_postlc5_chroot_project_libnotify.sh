#!/bin/bash

set -e
set -x

# libnotify 0.8.4 -- the desktop notification client library (libnotify.so.4
# + notify-send, the client side of the org.freedesktop.Notifications D-Bus
# API).  Exists because gnome-settings-daemon 46.0's top-level meson.build
# declares dependency('libnotify', version '>= 0.7.3') unconditionally and
# half of the plugins link it (power, media-keys, color, datetime,
# housekeeping, sharing, usb-protection).
#
# Fil-C fix (see the projeny patch): libnotify/libnotify.map (upstream's
# linker version script) gets `pizlonated*;` in its global: section -- with
# only `local: *;` the pizlonated_ forwarders the fil-C compiler emits into
# the shared object are hidden and every client fails to link on undefined
# pizlonated_notify_* symbols (house pattern: same fix as NM's libnm.ver,
# libnl's *.sym files and libnma's linker-script-binary.ver).
#
# Options (checked against meson_options.txt):
#   -Dtests=false          the test suite wants display access; not wanted.
#   -Dman=false            the notify-send man page is generated with
#                          xsltproc + the docbook-xsl stylesheets (neither is
#                          in the pizlonated chroot).
#   -Dgtk_doc=false        the API reference needs gi-docgen (not present).
#   -Ddocbook_docs=disabled the notification-spec HTML needs xmlto (not
#                          present; 'auto' would skip it anyway).
#   introspection stays enabled (feature, default): g-ir-scanner is in the
#   chroot, and Notify-0.7.gir/typelib come out of the build for free.
# gdk-pixbuf-2.0, glib-2.0 >= 2.62 and gio-2.0 are its hard deps and are
# present.

cd /sources
rm -rf pizlonated-libnotify
tar -xf pizlonated-libnotify.tar.gz
cd pizlonated-libnotify
meson setup build               \
    --prefix=/usr               \
    --buildtype=debugoptimized  \
    -Dtests=false               \
    -Dman=false                 \
    -Dgtk_doc=false             \
    -Ddocbook_docs=disabled
ninja -C build
ninja -C build install
cd ../..
rm -rf pizlonated-libnotify
hash -r

# --- gates ---------------------------------------------------------------------

echo "=== gate: the library + its .pc file ==="
test -e /usr/lib/libnotify.so
test -e /usr/lib/pkgconfig/libnotify.pc
pkg-config --modversion libnotify

echo "=== gate: the pizlonated_ forwarders are exported ==="
n=`nm -D --defined-only /usr/lib/libnotify.so.4 | grep -c pizlonated`
if test "$n" -lt 1; then
    echo "FATAL: libnotify exports no pizlonated_ forwarders (version script hid them)" >&2
    exit 1
fi
echo "pizlonated_ forwarders: $n"

echo "=== gate: headers + the introspection pair ==="
test -e /usr/include/libnotify/notify.h
test -e /usr/share/gir-1.0/Notify-0.7.gir
test -e /usr/lib/girepository-1.0/Notify-0.7.typelib

echo "=== gate: notify-send installed ==="
test -x /usr/bin/notify-send

echo "=== gate: the library links gtk-free (gdk-pixbuf + gobject only) ==="
ldd /usr/lib/libnotify.so.4 | grep -q libgobject-2.0
ldd /usr/lib/libnotify.so.4 | grep -q libgdk_pixbuf
if ldd /usr/lib/libnotify.so 2>&1 | grep -q 'not found'; then
    echo "FATAL: libnotify has unresolved shared libraries:" >&2
    ldd /usr/lib/libnotify.so 2>&1 | grep 'not found' >&2
    exit 1
fi
echo "ldd: clean"

echo "postlc5 libnotify: ALL GATES GREEN"
