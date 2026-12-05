#!/bin/bash

set -e
set -x

# gnome-keyring 46.2 -- the session-bus Secret Service (org.freedesktop.secrets)
# provider: the gnome-keyring-daemon with its D-Bus secrets service, so the
# shell's NetworkAgent (org.freedesktop.NetworkManager.secret-agent) can read
# stored WiFi secrets from the login keyring before popping the password
# dialog (with a real Secret Service the lookups succeed and the stored
# secrets prefill; with the 2f932158 shell commit keyring errors merely
# degrade to the dialog).
#
# Autotools build (configure.ac/Makefile.am -- not meson).  What it installs:
#   /usr/bin/gnome-keyring-daemon (+ the org.gnome.keyring bits)
#   /usr/share/dbus-1/services/org.freedesktop.secrets.service (THE activation
#     entry: Exec=gnome-keyring-daemon --start --foreground --components=secrets)
#   /usr/share/dbus-1/services/org.gnome.keyring.service (the daemon control
#     interface, org.gnome.keyring.Daemon)
#   /usr/share/dbus-1/services/org.freedesktop.impl.portal.Secret.service
#   /etc/xdg/autostart/gnome-keyring-secrets.desktop (OnlyShowIn includes
#     GNOME -- matches the exported XDG_CURRENT_DESKTOP) and the
#     gnome-keyring-pkcs11/-ssh ones (the ssh one is a no-op here: the ssh
#     component is not built, and the daemon compiles the ssh branch out).
#   /usr/lib/security/pam_gnome_keyring.so (PAM is enabled by default when
#     the headers+lib are found -- they are; pam-dir matches the pizlonated
#     Linux-PAM module dir, the same one pam_gdm.so installs into).
#   /usr/lib/gnome-keyring/devel/*.so -- the standalone PKCS#11 modules the
#     daemon loads in-process (g_module_open; their C_GetFunctionList entry
#     point comes from the -export-symbols-regex links, see the Fil-C fix
#     below).
#
# Options:
#   --prefix=/usr
#   --sysconfdir=/etc                 the XDG autostart desktop files install
#                                     under $(sysconfdir)/xdg/autostart;
#                                     autotools' default sysconfdir is
#                                     ${prefix}/etc (= /usr/etc), which is
#                                     NOT a path the pizlonated session
#                                     reads -- /etc/xdg/autostart is (house
#                                     pattern: libnl, ibus, gnome-menus...).
#   --with-pam-dir=/usr/lib/security  the pizlonated Linux-PAM 1.7.2 module
#                                     dir (pam_gdm.so lives there too).
#   --disable-doc                     the man pages are generated from
#                                     docbook XML with xsltproc + the
#                                     docbook-xsl stylesheets; xsltproc is
#                                     in the chroot but the stylesheets are
#                                     not (and would be fetched over the
#                                     network).  NOTE the flag name:
#                                     --disable-doc (singular); the help
#                                     string confusingly documents it as
#                                     "--enable-doc: Disable building
#                                     documentation".
#   ssh-agent component: OFF by default (needs openssh's agent bits wired
#                                     through; pizlix's ssh-agent story is
#                                     the openssh agent).
#
# Dependencies: glib >= 2.44, gck-1 >= 3.3.4 + gcr-3/gcr-base-3 >= 3.27.90
# (the gcr-3 3.41.2 package built just before this in this stage), libgcrypt
# (gpgrt-config present), p11-kit.  No systemd (no libsystemd); no gpg
# (GPG component compiled out; the gcr-3 build's -Dgpg_path is a gcr-3
# concern only).
#
# Fil-C fixes (projects/gnome-keyring.projeny):
# - configure + configure.ac: GLIB_VERSION_MAX_ALLOWED raised to 2_80 (only
#   MAX_ALLOWED; MIN_REQUIRED stays at upstream's 2.44).  The pizlonated
#   glib's GType is an int-derived pointer type; at the 2.44 pin the
#   installed glib's G_DEFINE_TYPE family expands into the gsize-static form,
#   which mixes gsize and GType -- int-conversion errors in every class's
#   get_type, i.e. the whole daemon fails to compile.  2.80 selects the
#   pointer-based _g_type_once_init_* boilerplate (the NetworkManager house
#   pattern).
# - configure: the bundled libtool's global-symbol-pipe machinery patched
#   for the Fil-C naming (the curl house pattern): nm only sees the
#   pizlonated_ aliases of exported symbols, so sympat matches
#   pizlonated_*, the C-decl/name sed transforms strip the prefix, and the
#   configure nm smoke test greps pizlonated_nm_test_var/func.  Without it
#   the configure test fails, global_symbol_pipe comes out empty, and every
#   -export-symbols-regex link (pam_gnome_keyring, the PKCS#11 modules)
#   dies on an `nm | | sed' pipeline.  With it the generated version scripts
#   export the pizlonated_ names -- which is what the pizlonated dlsym
#   (filc_dynamic.c prepends pizlonated_ before dlsym) looks up, exactly
#   like every other pizlonated shared library.
# - daemon/dbus/gkd-{daemon,internal,portal,portal-request,secrets}-generated.c
#   (the gdbus-codegen output shipped in the tarball): the _g_value_equal
#   switch over G_VALUE_TYPE() does not compile (GType is a pointer); if/else
#   chains over pointer equality instead (same fix as gcr's
#   gcr-mock-prompter.c).
# - pkcs11/gkm/gkm-manager.c: switch over spec->value_type -> if/else chain.
# - pkcs11/gkm/gkm-serializable.c: the hand-written get_type round-trips the
#   interface GType through a gsize guard with g_once_init_enter/leave;
#   under Fil-C that strips the pointer's object metadata (a capability-less
#   GType -> every GKM_IS_SERIALIZABLE check panics on use).  The guard is a
#   real GType now and the _pointer variants of g_once_init_* store a real
#   pointer (the dconf house pattern).

cd /sources
rm -rf pizlonated-gnome-keyring
tar -xf pizlonated-gnome-keyring.tar.gz
cd pizlonated-gnome-keyring
mkdir -v filc-build
cd filc-build
../configure --prefix=/usr            \
             --sysconfdir=/etc        \
             --with-pam-dir=/usr/lib/security \
             --disable-doc
make
make install
cd ../..
rm -rf pizlonated-gnome-keyring
hash -r

# --- gates ---------------------------------------------------------------------

echo "=== gate: the daemon binary ==="
test -x /usr/bin/gnome-keyring-daemon
/usr/bin/gnome-keyring-daemon --version

echo "=== gate: the dbus activation files ==="
test -e /usr/share/dbus-1/services/org.freedesktop.secrets.service
grep -q "Exec=/usr/bin/gnome-keyring-daemon --start --foreground --components=secrets" \
    /usr/share/dbus-1/services/org.freedesktop.secrets.service
test -e /usr/share/dbus-1/services/org.gnome.keyring.service
test -e /usr/share/dbus-1/services/org.freedesktop.impl.portal.Secret.service

echo "=== gate: the XDG autostart entries ==="
test -e /etc/xdg/autostart/gnome-keyring-secrets.desktop
grep -q "gnome-keyring-daemon" /etc/xdg/autostart/gnome-keyring-secrets.desktop
test -e /etc/xdg/autostart/gnome-keyring-pkcs11.desktop

echo "=== gate: the PAM module (for the gdm-password unlock) ==="
test -e /usr/lib/security/pam_gnome_keyring.so
nm -D --defined-only /usr/lib/security/pam_gnome_keyring.so | grep -q pizlonated_pam_sm_authenticate
nm -D --defined-only /usr/lib/security/pam_gnome_keyring.so | grep -q pizlonated_pam_sm_open_session

echo "=== gate: the PKCS#11 modules export their entry points (export-symbols-regex fix) ==="
# The standalone PKCS#11 modules link with -export-symbols-regex
# 'C_GetFunctionList...' and install into p11-kit's module path dir
# (pkcs11standalonedir).  The daemon loads them in-process through g_module_
# (dlopen + dlsym, which the pizlonated runtime routes through the
# pizlonated_ prefix), so the exported entry point must be the
# pizlonated_C_GetFunctionList alias -- i.e. the version script generated
# from the (fixed) libtool symbol pipe must list the pizlonated_ names.
test -d /usr/lib/gnome-keyring/devel
for m in /usr/lib/gnome-keyring/devel/*.so; do
    if ! nm -D --defined-only $m | grep -q pizlonated_C_GetFunctionList; then
        echo "FATAL: $m does not export pizlonated_C_GetFunctionList" >&2
        exit 1
    fi
done

echo "=== gate: ldd clean on the daemon ==="
if ldd /usr/bin/gnome-keyring-daemon 2>&1 | grep -q 'not found'; then
    echo "FATAL: gnome-keyring-daemon has unresolved shared libraries:" >&2
    ldd /usr/bin/gnome-keyring-daemon 2>&1 | grep 'not found' >&2
    exit 1
fi
ldd /usr/bin/gnome-keyring-daemon | grep -q libgck-1
ldd /usr/bin/gnome-keyring-daemon | grep -q libgcr-base-3
ldd /usr/bin/gnome-keyring-daemon | grep -q libgcrypt
echo "ldd: clean"

echo "=== gate: ldd clean on the PAM module ==="
if ldd /usr/lib/security/pam_gnome_keyring.so 2>&1 | grep -q 'not found'; then
    echo "FATAL: pam_gnome_keyring.so has unresolved shared libraries:" >&2
    ldd /usr/lib/security/pam_gnome_keyring.so 2>&1 | grep 'not found' >&2
    exit 1
fi
echo "ldd: clean"

hash -r

echo "postlc5 gnome-keyring: ALL GATES GREEN"
