#!/bin/bash

set -e
set -x

ulimit -c unlimited

test "x$FILCSRC" != "x"
test -d $FILCSRC
test -d $FILCSRC/projects

test $EUID -eq `stat -c %u $FILCSRC`

cd $FILCSRC

# Packaging for the merged postlc5 stage: the audio trio + gdm (the old
# postlc12 sub1, minus the libtool repackage -- the postlc stage's part2
# builds the fixed libtool from the projeny package, and nothing in this
# stage re-builds it) plus the LibreOffice tarball downloads (moved here
# from the old postlc6 sub1).

rm -vf projects/*/pizlonated-*.tar.gz

# Download large tarballs that are too big to commit to git.
# Each tarball is verified with SHA256 (using sha256sum from coreutils).
download_tarball() {
    local url="$1"
    local filename="$2"
    local expected_sha256="$3"
    local filepath="pizlix/$filename"

    if [ -f "$filepath" ]; then
        local actual_sha256=$(sha256sum "$filepath" | cut -d' ' -f1)
        if [ "$actual_sha256" = "$expected_sha256" ]; then
            echo "Already have $filename (sha256 verified)"
            return 0
        fi
        echo "sha256 mismatch for $filename, re-downloading"
        rm -f "$filepath"
    fi

    echo "Downloading $filename from $url"
    # Retry + resume: transient CDN flakiness killed a 4-hour one-shot build
    # here (curl error 92, "HTTP/2 stream not closed cleanly", from
    # archives.boost.org mid-transfer).  Plain --retry does not cover such
    # errors, so --retry-all-errors retries on any error, and --continue-at -
    # resumes the partial file from where the failed attempt left off
    # instead of restarting a 120MB download from byte 0.
    curl -L --retry 5 --retry-all-errors --continue-at - -o "$filepath" "$url"

    local actual_sha256=$(sha256sum "$filepath" | cut -d' ' -f1)
    if [ "$actual_sha256" != "$expected_sha256" ]; then
        echo "ERROR: sha256 mismatch for $filename after download"
        echo "Expected: $expected_sha256"
        echo "Actual:   $actual_sha256"
        return 1
    fi
    echo "Downloaded $filename (sha256 verified)"
}

download_tarball "https://download.documentfoundation.org/libreoffice/src/24.8.0/libreoffice-24.8.0.3.tar.xz" \
    "libreoffice-24.8.0.3.tar.xz" \
    "5b11468cd1b68c05c33b151fcd7d044eea0c7e1dbf4bda028b490e18df7d78c1"

download_tarball "https://download.documentfoundation.org/libreoffice/src/24.8.0/libreoffice-dictionaries-24.8.0.3.tar.xz" \
    "libreoffice-dictionaries-24.8.0.3.tar.xz" \
    "b4e9a20e94b96179e46648dc565bde1b80511c15ad8f95287574058bbd97bb9a"

download_tarball "https://download.documentfoundation.org/libreoffice/src/24.8.0/libreoffice-help-24.8.0.3.tar.xz" \
    "libreoffice-help-24.8.0.3.tar.xz" \
    "7653e34fa2139fa6818d644208a0fc9e4e43be18d669c020f38c8dab161671ed"

download_tarball "https://download.documentfoundation.org/libreoffice/src/24.8.0/libreoffice-translations-24.8.0.3.tar.xz" \
    "libreoffice-translations-24.8.0.3.tar.xz" \
    "5e2706a6b0339b3424a3fb75c83b73817603722baf8fa11a9b84dc9a65ece55c"

# Download LibreOffice external dependency tarballs.
# The chroot has no network access, so `make fetch` cannot download these
# ~136 tarballs inside the chroot.  Download them here (outside the chroot);
# they are copied into the chroot and symlinked into external/tarballs/ by
# the LO build script.
./pizlix/download_libreoffice_external_tarballs.sh

# The login-manager projeny packages, all URL-style (no tarball checked
# into git).
#
# gdm 46.2 is the point of the stage: the GNOME Display Manager, so Pizlix
# boots into the GNOME login window on tty1 (runlevel 5, inittab respawn --
# gdm 46.2 runs in the foreground) and starts user sessions through
# /usr/share/wayland-sessions/pizlix-gnome.desktop.  Its two mandatory
# patches live in the projeny file: the greeter session's RequiredComponents
# reduced to org.gnome.Shell (the greeter session lists no gsd components --
# the session daemons arrive through /etc/xdg/autostart instead, now that
# gnome-settings-daemon is built in this stage) and the
# data/pam-lfs/*.pam files rewritten for the pizlonated PAM stack (elogind
# instead of systemd, no gnome-keyring, the nonexistent system-* includes
# inlined).
#
# libcanberra 0.30 exists only because gdm's meson.build declares
# libcanberra-gtk3 >= 0.4 UNCONDITIONALLY (meson.build:66 -- only
# utils/gdm-screenshot consumes it); the option of patching gdm instead was
# rejected.  Its own configure hard-requires vorbisfile, hence:
# libvorbis 1.3.7, hence: libogg 1.3.5.  libcanberra's projeny patch also
# guards its X11-only helpers on GDK_WINDOWING_X11 (the pizlonated gtk3 is
# built targets=broadway,wayland -- no gdkx.h in the chroot).
#
# libnotify 0.8.4 exists because gnome-settings-daemon 46.0 hard-requires
# libnotify >= 0.7.3 (meson.build:105) and half of the plugins link it;
# hence gnome-settings-daemon 46.0: the gsd GSettings schemas (power +
# media-keys for the control-center panels, peripherals + color for
# gnome-shell) are provided canonically instead of vendored, the
# /etc/xdg/autostart/org.gnome.SettingsDaemon.*.desktop entries exist, and
# gsd-media-keys carries the relocatable custom-keybinding schema behind
# the Super-T terminal binding.  Its projeny patch makes gtk+-x11-3.0
# optional (no X11 gtk backend) and forces the wacom/xsettings plugins off.
#
# gcr-3 3.41.2 + gnome-keyring 46.2 are the Secret Service (org.freedesktop.
# secrets) pair: gnome-keyring 46.2 links the gck-1/gcr-base-3 API (only
# gcr-4/gck-2 were installed before -- the API gnome-keyring links is the
# gcr-3 series one), so gcr-3 3.41.2 (the last gcr-3 release) is packaged
# first and gnome-keyring 46.2 second.  gnome-keyring 46.2 is the canonical
# session-bus Secret Service provider (org.freedesktop.secrets activation
# + the XDG autostart entry + pam_gnome_keyring.so), which the shell's
# NetworkAgent queries for stored WiFi secrets before showing the password
# dialog.
filc/projeny package projects/libogg.projeny projects/libogg/pizlonated-libogg.tar.gz
filc/projeny package projects/libvorbis.projeny projects/libvorbis/pizlonated-libvorbis.tar.gz
filc/projeny package projects/libcanberra.projeny projects/libcanberra/pizlonated-libcanberra.tar.gz
filc/projeny package projects/libnotify.projeny projects/libnotify/pizlonated-libnotify.tar.gz
filc/projeny package projects/gnome-settings-daemon.projeny projects/gnome-settings-daemon/pizlonated-gnome-settings-daemon.tar.gz
filc/projeny package projects/gcr-3.projeny projects/gcr-3/pizlonated-gcr-3.tar.gz
filc/projeny package projects/gnome-keyring.projeny projects/gnome-keyring/pizlonated-gnome-keyring.tar.gz
filc/projeny package projects/gdm.projeny projects/gdm/pizlonated-gdm.tar.gz

ls -la projects/libogg/pizlonated-libogg.tar.gz \
       projects/libvorbis/pizlonated-libvorbis.tar.gz \
       projects/libcanberra/pizlonated-libcanberra.tar.gz \
       projects/libnotify/pizlonated-libnotify.tar.gz \
       projects/gnome-settings-daemon/pizlonated-gnome-settings-daemon.tar.gz \
       projects/gcr-3/pizlonated-gcr-3.tar.gz \
       projects/gnome-keyring/pizlonated-gnome-keyring.tar.gz \
       projects/gdm/pizlonated-gdm.tar.gz
