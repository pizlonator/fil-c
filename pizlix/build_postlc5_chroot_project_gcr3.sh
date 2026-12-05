#!/bin/bash

set -e
set -x

# gcr-3 3.41.2 -- the last release of the gcr-3 series (the gck-1 /
# gcr-base-3 / gcr-3 / gcr-ui-3 API).  Exists because gnome-keyring 46.2
# (built right after this, also in this stage -- the session-bus Secret
# Service, org.freedesktop.secrets, that the shell's NetworkAgent asks for
# WiFi secrets) links gck-1 and gcr-base-3: gnome-keyring 46's PKCS#11 glue
# is written against gck-1, and the gck-2/gcr-4 stack (projects/gcr.projeny,
# postlc3) cannot satisfy that.  Co-installable with gcr-4 by design:
# distinct sonames (libgck-1.so.0 / libgcr-base-3.so.1 / libgcr-ui-3.so.1 vs
# libgck-2.so.2 / libgcr-4.so.4), .pc files (gck-1/gcr-base-3/gcr-3/gcr-ui-3
# vs gck-2/gcr-4), headers (gck-1/, gcr-3/ vs gck-2/, gcr-4/) and girs/
# typelibs (Gck-1/Gcr-3/GcrUi-3 vs Gck-2/Gcr-4).
#
# Options (checked against meson_options.txt):
#   -Dintrospection=true (default): the Gck-1/Gcr-3/GcrUi-3 girs/typelibs.
#   -Dgtk=true (default): gtk3 is installed (postlc2).  Builds the ui
#     library and gcr-prompter -- the binary behind gcr-3's
#     org.gnome.keyring.SystemPrompter/PrivatePrompter D-Bus service files
#     (which install regardless; gnome-shell implements the prompter itself,
#     but gcr-prompter is the generic fallback).
#   -Dgtk_doc=false: gi-docgen is not vendored.
#   -Dgpg_path=/usr/bin/gpg2: upstream runs find_program('gpg2', 'gpg') (a
#     hard error when missing) only when gpg_path is empty; passing a path
#     skips the lookup.  gnupg is not ported -- the path is only used by the
#     GnuPG importer, which gnome-keyring does not exercise.
#   -Dssh_agent=false: gcr-3's own ssh-agent component (the gcr-ssh-agent
#     binary + its dbus service).  gnome-keyring has its own (left off too:
#     it needs openssh's agent bits, and pizlix's ssh-agent story is the
#     openssh one).  ssh-add/ssh-agent ARE in the chroot (openssh is built),
#     so meson setup's find_program()s pass regardless of this flag.
#   -Dsystemd=disabled: no libsystemd/systemd pc files in the chroot.
#
# Fil-C fixes (projects/gcr-3.projeny):
# - meson.build: probe vala once (add_languages('vala', required: false)) and
#   gate the three gnome.generate_vapi() calls (gck/, gcr/, ui/) on it --
#   gcr-3.41.2 predates the 'vapi' meson option upstream gcr-4 grew, so with
#   introspection enabled it hard-requires vapigen at setup time.  No valac
#   in the pizlonated chroot (gcr-4 gets the same skip from -Dvapi=false).
# - gck/libgck.map + gcr/libgcr-base.map + ui/libgcr-ui.map:
#   + pizlonated*;  (the linker version scripts would otherwise hide the
#   pizlonated_ forwarders from consumers -- house pattern: libnotify,
#   gcr-4's libgck.map/libgcr.map, NM's libnm.ver).
# - gcr/gcr-mock-prompter.c + gcr/gcr-system-prompter.c +
#   ui/gcr-collection-model.c + ui/frob-prompt.c: switch over GType does not
#   compile (the Fil-C glib represents GType as an int-derived pointer
#   type); if/else chains over pointer equality instead (same fix as
#   gcr-4's gcr-mock-prompter.c/gcr-system-prompter.c).
# - ui/gcr-live-search.c: GDK_TYPE_EVENT | G_SIGNAL_TYPE_STATIC_SCOPE goes
#   through uintptr_t (GType is a pointer; same fix as dconf's client.c).

cd /sources
rm -rf pizlonated-gcr-3
tar -xf pizlonated-gcr-3.tar.gz
cd pizlonated-gcr-3
mkdir -v filc-build
cd filc-build
meson setup ..                  \
      --prefix=/usr             \
      --buildtype=debugoptimized \
      -Dgtk_doc=false           \
      -Dgpg_path=/usr/bin/gpg2  \
      -Dssh_agent=false         \
      -Dsystemd=disabled
ninja
ninja install
cd ../..
rm -rf pizlonated-gcr-3
hash -r

# --- gates ---------------------------------------------------------------------

echo "=== gate: the libraries + their .pc files ==="
for pc in gck-1 gcr-base-3 gcr-3 gcr-ui-3; do
    test -e /usr/lib/pkgconfig/$pc.pc
    pkg-config --modversion $pc
done
for lib in libgck-1.so libgcr-base-3.so libgcr-ui-3.so libgcr-3.so; do
    test -e /usr/lib/$lib
done
# libgcr-3.so is the historical-name symlink to libgcr-ui-3.so (the
# post-install script links them; gcr-XX == gcr-ui-XX since 3.x).
readlink /usr/lib/libgcr-3.so | grep -q libgcr-ui-3

echo "=== gate: the gcr-4 stack is untouched (co-installability) ==="
pkg-config --modversion gck-2 gcr-4
test -e /usr/lib/libgck-2.so
test -e /usr/lib/libgcr-4.so
test -e /usr/lib/pkgconfig/gck-2.pc
test -e /usr/lib/pkgconfig/gcr-4.pc

echo "=== gate: the headers ==="
test -e /usr/include/gck-1/gck/gck.h
test -e /usr/include/gcr-3/gcr/gcr-base.h

echo "=== gate: the introspection pairs ==="
test -e /usr/share/gir-1.0/Gck-1.gir
test -e /usr/lib/girepository-1.0/Gck-1.typelib
test -e /usr/share/gir-1.0/Gcr-3.gir
test -e /usr/lib/girepository-1.0/Gcr-3.typelib
test -e /usr/share/gir-1.0/GcrUi-3.gir
test -e /usr/lib/girepository-1.0/GcrUi-3.typelib

echo "=== gate: the pizlonated_ forwarders are exported (version-script fix) ==="
for lib in /usr/lib/libgck-1.so.0 /usr/lib/libgcr-base-3.so.1 /usr/lib/libgcr-ui-3.so.1; do
    n=`nm -D --defined-only $lib | grep -c pizlonated`
    if test "$n" -lt 1; then
        echo "FATAL: $lib exports no pizlonated_ forwarders (version script hid them)" >&2
        exit 1
    fi
    echo "$lib: $n pizlonated_ forwarders"
done

echo "=== gate: the prompter binary + its dbus service files ==="
test -x /usr/libexec/gcr-prompter
test -e /usr/share/dbus-1/services/org.gnome.keyring.SystemPrompter.service
test -e /usr/share/dbus-1/services/org.gnome.keyring.PrivatePrompter.service

echo "=== gate: ldd clean on the three libraries ==="
for lib in /usr/lib/libgck-1.so.0 /usr/lib/libgcr-base-3.so.1 /usr/lib/libgcr-ui-3.so.1; do
    if ldd $lib 2>&1 | grep -q 'not found'; then
        echo "FATAL: $lib has unresolved shared libraries:" >&2
        ldd $lib 2>&1 | grep 'not found' >&2
        exit 1
    fi
done
echo "ldd: clean"

hash -r

echo "postlc5 gcr-3: ALL GATES GREEN"
