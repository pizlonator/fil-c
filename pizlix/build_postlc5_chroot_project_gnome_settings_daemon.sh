#!/bin/bash

set -e
set -x

# gnome-settings-daemon 46.0 -- the GNOME session daemon.  Built for three
# things the pizlonated desktop was missing:
#
# 1. THE GSD GSETTINGS SCHEMAS.  gnome-control-center's power/keyboard
#    panels open org.gnome.settings-daemon.plugins.power / plugins.media-keys
#    (g_settings_new aborts the app when the schema is missing), and
#    gnome-shell reads peripherals + plugins.color; both packages used to
#    vendor copies of these files (gnome-shell data/, g-c-c shell/) -- gsd
#    now provides them canonically, together with plugins.xsettings,
#    plugins.*, and the org.gnome.settings-daemon.enums.xml it generates
#    from data/gsd-enums.h with glib-mkenums.  glib-compile-schemas refuses
#    duplicate schema ids, so the vendored copies are removed below BEFORE
#    ninja install (the dedup that used to live in those two packages; a
#    fresh chain no longer installs them at all).
# 2. gsd-media-keys, whose relocatable custom-keybinding schema backs the
#    Super-T "open a terminal" binding (seeded as a dconf system db by
#    build_postlc5_chroot_setup_scripts_for_gdm.sh -- relocatable schemas
#    cannot be set through a gschema.override).
# 3. The notification daemons (gsd-power et al) that talk to
#    org.freedesktop.Notifications.
#
# Autostart: gsd's plugins/meson.build installs an
# /etc/xdg/autostart/org.gnome.SettingsDaemon.<Plugin>.desktop for EVERY
# plugin (a Real one with Exec=/usr/libexec/gsd-<plugin> for enabled
# plugins, a Hidden Exec=false dummy for disabled ones), so no vendored
# autostart files are needed; gnome-session picks them up via
# OnlyShowIn=GNOME in both the greeter and the user session.
#
# Meson flags (checked against meson_options.txt):
#   -Dalsa=false      no ALSA in the pizlonated chroot (the "ALSA is not
#                     optional on Linux" assert is dropped by the projeny
#                     patch); media-keys' volume control rides libpulse
#                     through the gvc subproject, which gets the same
#                     option.
#   -Dcups=false      no cups .pc (also disables print-notifications).
#   -Dsmartcard=false no smartcard reader; gck-2 is present but unused.
#   -Dwwan=false      no mm-glib .pc (ModemManager is not built).
#   -Dsystemd=false   elogind, not systemd: no libsystemd.pc and no
#                     systemduserunitdir (the unit template install is
#                     skipped; the autostart files are what the session
#                     uses).
#   network_manager / colord / gudev / wayland stay enabled: libnm,
#   colord, gudev-1.0 and gdk-wayland-3.0 are all in the chroot.
#   libgvc builds as the meson subproject shipped in the tarball
#   (subprojects/gvc, static, alsa=false -- no network fetch needed).
#
# Fil-C fixes (see the projeny patch): #1 gtk+-x11-3.0 is required:false --
# the pizlonated gtk3 is built targets=broadway,wayland, so there is no
# gtk+-x11-3.0.pc and no gdk/gdkx.h; plugins/common consumes the dependency
# only when found and the X11-only code is guarded on GDK_WINDOWING_X11
# (gsd-input-helper.c, gpm-common.c's X screensaver helpers,
# gsd-keyboard-manager.c's bell), following the libcanberra precedent; #2
# the wacom plugin is forced off (auto-enabled on Linux with no option and
# hard-requires libwacom.pc, absent here); #3 the xsettings plugin is
# disabled (its main.c hardcodes gdk_set_allowed_backends ("x11"), which
# cannot initialize against an X11-less gtk3); #4 plugins/sharing links
# libelogind for sd_pid_get_user_unit when libsystemd is missing.

cd /sources
rm -rf pizlonated-gnome-settings-daemon
tar -xf pizlonated-gnome-settings-daemon.tar.gz
cd pizlonated-gnome-settings-daemon

# Schema dedup (see the header): glib-compile-schemas refuses duplicate
# schema ids, and gsd's post-install step recompiles the whole
# /usr/share/glib-2.0/schemas db at install time.  Remove the copies the
# old gnome-shell / gnome-control-center builds vendored (a fresh chain no
# longer installs them; rm -f keeps this idempotent for older snapshots).
for f in org.gnome.settings-daemon.peripherals.gschema.xml          \
         org.gnome.settings-daemon.plugins.color.gschema.xml        \
         org.gnome.settings-daemon.plugins.power.gschema.xml        \
         org.gnome.settings-daemon.plugins.media-keys.gschema.xml   \
         org.gnome.settings-daemon.enums.xml; do
    if test -e /usr/share/glib-2.0/schemas/$f; then
        echo "removing vendored schema copy: /usr/share/glib-2.0/schemas/$f"
        rm -f /usr/share/glib-2.0/schemas/$f
    fi
done

meson setup build               \
    --prefix=/usr               \
    --buildtype=debugoptimized  \
    -Dalsa=false                \
    -Dcups=false                \
    -Dsmartcard=false           \
    -Dwwan=false                \
    -Dsystemd=false
ninja -C build
ninja -C build install
cd ../..
rm -rf pizlonated-gnome-settings-daemon
hash -r

# --- gates ---------------------------------------------------------------------

echo "=== gate: the daemons Pizlix cares about ==="
test -x /usr/libexec/gsd-media-keys
test -x /usr/libexec/gsd-power
ls /usr/libexec/ | grep '^gsd-'

echo "=== gate: the autostart entries gsd installed itself ==="
for f in org.gnome.SettingsDaemon.MediaKeys.desktop org.gnome.SettingsDaemon.Power.desktop; do
    test -e /etc/xdg/autostart/$f
done
grep -q "Exec=/usr/libexec/gsd-media-keys" /etc/xdg/autostart/org.gnome.SettingsDaemon.MediaKeys.desktop
grep -q "Exec=/usr/libexec/gsd-power" /etc/xdg/autostart/org.gnome.SettingsDaemon.Power.desktop
grep -q "X-GNOME-Autostart-Phase=Initialization" /etc/xdg/autostart/org.gnome.SettingsDaemon.MediaKeys.desktop
cat /etc/xdg/autostart/org.gnome.SettingsDaemon.MediaKeys.desktop

echo "=== gate: the schemas gsd installed + the enums file ==="
for f in org.gnome.settings-daemon.peripherals.gschema.xml          \
         org.gnome.settings-daemon.plugins.color.gschema.xml        \
         org.gnome.settings-daemon.plugins.power.gschema.xml        \
         org.gnome.settings-daemon.plugins.media-keys.gschema.xml   \
         org.gnome.settings-daemon.enums.xml; do
    test -e /usr/share/glib-2.0/schemas/$f
done
ls /usr/share/glib-2.0/schemas/ | grep settings-daemon

echo "=== gate: the compiled db carries the four gsd schemas ==="
for id in org.gnome.settings-daemon.peripherals          \
          org.gnome.settings-daemon.plugins.color        \
          org.gnome.settings-daemon.plugins.power        \
          org.gnome.settings-daemon.plugins.media-keys; do
    n=`strings /usr/share/glib-2.0/schemas/gschemas.compiled | grep -c "$id"`
    if test "$n" -lt 1; then
        echo "FATAL: schema $id missing from the compiled db" >&2
        exit 1
    fi
    echo "$id: $n"
done
n=`strings /usr/share/glib-2.0/schemas/gschemas.compiled | grep -c "custom-keybindings"`
if test "$n" -lt 1; then
    echo "FATAL: the media-keys custom-keybinding schema is missing" >&2
    exit 1
fi

echo "=== gate: glib-compile-schemas accepts the directory (no duplicates) ==="
glib-compile-schemas --dry-run /usr/share/glib-2.0/schemas/
echo "schema db consistent"

echo "=== gate: ldd clean on the two daemons ==="
for f in /usr/libexec/gsd-media-keys /usr/libexec/gsd-power; do
    if ldd $f 2>&1 | grep -q 'not found'; then
        echo "FATAL: $f has unresolved shared libraries:" >&2
        ldd $f 2>&1 | grep 'not found' >&2
        exit 1
    fi
done
echo "ldd: clean"

echo "postlc5 gnome-settings-daemon: ALL GATES GREEN"
