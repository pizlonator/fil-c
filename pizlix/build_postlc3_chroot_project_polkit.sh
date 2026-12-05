#!/bin/bash

set -e
set -x

# Built in postlc3: gnome-control-center (later in this
# stage) hard-requires polkit-gobject-1 at meson setup, and accountsservice
# (also this stage, built after polkit) hard-requires it too;
# gnome-shell (also this stage, after g-c-c) additionally needs the
# Polkit-1.0/PolkitAgent-1.0
# typelibs produced here.  Its own deps are all earlier-or-in-stage: glib
# (postlc2), expat (postlc), duktape (built just before this script),
# Linux-PAM (built at the top of this stage), libelogind (elogind build
# earlier in this stage), gobject-introspection (postlc2).

# polkit 126 (PolicyKit authorization manager).
#
# Flags (checked against meson_options.txt):
# -D session_tracking=elogind: the chroot has libelogind (no libsystemd);
#   logind would need libsystemd.
# -D os_type=lfs: makes the privileged group "wheel" (polkit's default admin
#   identities become unix-group:wheel); also picks the lfs branch of the PAM
#   config template.
# -D pam_include=system-auth: plain os_type=lfs generates a PAM config that
#   includes system-auth for auth but system-account/system-password/
#   system-session for the other phases, and pizlix's BLFS-style /etc/pam.d
#   only has the single combined system-auth file.  Linux-PAM turns a missing
#   include target into an always-fail handler for that phase, so
#   pam_acct_mgmt() in the setuid polkit-agent-helper-1 would ALWAYS fail and
#   the polkit dialog would reject every correct password ("Sorry, that
#   didn't work").  system-auth is a combined file (auth + account + password
#   + session), so include it in every phase; PAM's "include" processes only
#   the lines of the phase being run (exactly how /etc/pam.d/chpasswd ->
#   system-auth works here).
# -D authfw=pam (default): Linux-PAM is installed.
# -D introspection=true (default): we need Polkit-1.0 and PolkitAgent-1.0
#   typelibs for gnome-shell.
# -D tests=false, man=false, gtk_doc=false, gettext=false (all defaults):
#   keep it minimal.
# -D libs-only=false (default): we also build polkitd/pkexec.  The build does
#   NOT need the polkitd user (meson_post_install.py only chowns pkexec and
#   rules.d when the user exists and prints a notice otherwise), but we create
#   the user anyway so the daemon is usable at runtime.
#
# Fil-C fixes (folded into projects/polkit.projeny):
# - src/symbol.map: pizlonated* export (consumers link the pizlonated_ thunks).
# - GType-typed g_once_init statics (enum templates, PolkitIdentity,
#   PolkitSubject, PolkitBackendActionLookup): gpointer + _pointer variants,
#   so the GType keeps its pointer representation under the Fil-C glib.
getent passwd polkitd >/dev/null || useradd -r -M -d / -s /bin/false polkitd

cd /sources
rm -rf pizlonated-polkit
tar -xf pizlonated-polkit.tar.gz
cd pizlonated-polkit
mkdir -v filc-build
cd filc-build
meson setup ..                    \
      --prefix=/usr               \
      --buildtype=debugoptimized  \
      -Dsession_tracking=elogind  \
      -Dos_type=lfs               \
      -Dpam_include=system-auth   \
      -Dtests=false               \
      -Dman=false                 \
      -Dgtk_doc=false             \
      -Dgettext=false
ninja
ninja install
cd ../..
rm -rf pizlonated-polkit
hash -r

# Gate: the installed PAM config must pull every phase from system-auth
# (which exists) and must not reference system-account/system-password/
# system-session (which pizlix does not have; a missing include target
# becomes an always-fail handler in Linux-PAM).
test "$(grep -cE 'include[[:space:]]+system-auth$' /usr/lib/pam.d/polkit-1)" = 4
if grep -qE 'include[[:space:]]+(system-account|system-password|system-session)' \
       /usr/lib/pam.d/polkit-1; then
    echo "FAIL: polkit-1 PAM config references missing system-* include targets"
    exit 1
fi
echo "polkit-1 PAM config:"
cat /usr/lib/pam.d/polkit-1
