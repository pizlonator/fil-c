#!/bin/bash

set -e
set -x

# emacs 30.1 -- moved here from postlc2, where it built terminal-only
# (--without-all --without-x).  This is the ONE emacs build; it lives after
# the GTK stack (gtk3 is postlc2, cairo/dbus land early in this stage) so it
# can be built with pgtk:
#
# Options:
#   --with-pgtk: the pure-GTK build -- no X toolkit of its own; draws through
#     GDK/Wayland, so the same binary pops the GTK GUI when launched under
#     GNOME (or over XWayland) and runs in a terminal with `emacs -nw`.
#     mg stays for the frozen postlc stage, which has no GUI stack.
#   --without-x: no X-specific code; pgtk is the window system.
#   --without-rsvg: librsvg is a postlc4 package, so it cannot be linked
#     here; without it the SVG image type soft-degrades (configure leaves
#     HAVE_RSVG unset and emacs just does not display SVG).  NOTE: postlc4's
#     librsvg smoke tests use the installed emacs.svg icon, so emacs must be
#     installed before postlc4 -- postlc3 satisfies that.
#   --with-dumping=none --with-pdumper=no --with-unexec=no: the Fil-C
#     workaround (commit e24fc2434b90 "Make emacs run in Fil-C, just without
#     dumping"); the default dumping modes break under Fil-C, so every load
#     happens at startup instead of at dump time.
#   Everything else is default-on and auto-enabled where the dep exists as
#   of this stage: gnutls, dbus, gsettings, harfbuzz, xml2, zlib, and the
#   images png/jpeg/tiff/webp (gif soft-degrades: no giflib in the chroot).
#
# The `cp -rv emacs-lisp/* /usr/share/emacs/site-lisp/` tail is the same
# line the old postlc2 block ran; /sources/emacs-lisp is staged by the
# frozen postlc stage (build_postlc.sh).

cd /sources

rm -rf pizlonated-emacs
tar -xf pizlonated-emacs.tar.gz
cd pizlonated-emacs
./configure --with-pgtk --without-x \
            --with-dumping=none --with-pdumper=no --with-unexec=no \
            --without-rsvg \
            --prefix=/usr
make
make install

# --- gates (before the rm -rf, so src/config.h is available) -------------------

echo "=== gate: the binary ==="
test -x /usr/bin/emacs-30.1 && ls -la /usr/bin/emacs /usr/bin/emacsclient

echo "=== gate: version ==="
/usr/bin/emacs --version | head -2

echo "=== gate: pgtk + cairo + gtk3 in config.h ==="
grep -E '^#define (HAVE_PGTK|USE_CAIRO|HAVE_GTK3) 1' src/config.h

echo "=== gate: ldd (no 'not found'; gtk3/wayland/cairo/pango linked) ==="
if ldd /usr/bin/emacs-30.1 | grep 'not found'; then
    echo "FATAL: /usr/bin/emacs-30.1 has unresolved shared libraries" >&2
    exit 1
fi
ldd /usr/bin/emacs-30.1 | grep -E 'libgtk-3|libwayland-client|libcairo|libpango'

echo "=== gate: batch smoke ==="
/usr/bin/emacs --batch --eval '(princ emacs-version)(terpri)'

echo "=== gate: the desktop files ==="
test -e /usr/share/applications/emacs.desktop
# The `s/display=[^ ]*/reuse-frame/` sed in make install only runs when
# HAVE_PGTK=yes (Makefile.in's USE_WAYLAND_DISPLAY_SED_CMD), so seeing
# --reuse-frame in the installed emacsclient.desktop proves the pgtk build.
grep -q 'reuse-frame' /usr/share/applications/emacsclient.desktop

cd ..
rm -rf pizlonated-emacs
hash -r

cp -rv emacs-lisp/* /usr/share/emacs/site-lisp/

hash -r

echo "postlc3 emacs: ALL GATES GREEN"
