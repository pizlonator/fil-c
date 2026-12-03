#!/bin/bash

set -e
set -x

ulimit -c unlimited

# The kernel rebuild for the modular-WiFi/Ethernet switch.
#
# The WiFi stack (CONFIG_CFG80211, CONFIG_MAC80211, CONFIG_IWLWIFI,
# CONFIG_IWLMVM, CONFIG_IWLDVM) and the common Ethernet drivers
# (CONFIG_E100, CONFIG_E1000, CONFIG_E1000E, CONFIG_IGC, CONFIG_R8169,
# CONFIG_TIGON3) build as MODULES now, on top of CONFIG_MAC80211_HWSIM=m
# (the mac80211 hardware simulator -- virtual WiFi radios for QEMU testing
# of the cfg80211/mac80211 stack; =m so real boots do not auto-create
# radios).  RFKILL and the firmware loader stay builtin (=y).
#
# WHY modular: the builtin iwlwifi probes at t~1.0s on the Dell Latitude
# 7350, BEFORE the rootfs mounts (t~2.65s), so every request_firmware()
# fetch fails with -ENOENT and the WiFi never comes up.  As modules, the
# drivers load via udev coldplug (80-drivers.rules -> kmod load on
# MODALIAS, /sbin/modprobe for request_module) AFTER the rootfs is up, when
# /lib/firmware is reachable -- the firmware fetches succeed.  The firmware
# manifest that serves them now reads BOTH sources, builtin AND modular
# (see build_postlc3_chroot_project_firmware.sh), because the
# MODULE_FIRMWARE() declarations moved out of modules.builtin.modinfo into
# the .ko files' .modinfo sections with this switch.
#
# This is a drop-in re-run of ONLY the kernel block of part2 (the
# `tar -xf pizlonated-linux.tar.gz` .. /etc/modprobe.d/usb.conf block,
# part2 lines 636-651), in the mutter_gir drop-in style: same commands,
# same order, run in the chroot with CWD=/sources.  perf (part2 lines
# 653-693) is NOT rebuilt: it is already installed and a kernel rebuild
# does not invalidate it.
#
# The config is the tracked pizlix/linux-config-6.10.5: the kernel block
# does `cp -v ../linux-config-6.10.5 .config` -- i.e. /sources/
# linux-config-6.10.5, which build_postlc3.sh stages from the tracked file
# (the full chain gets it via build_copy_stuff.sh copying it to /sources;
# the recovery chain picks it up because build_postlc3.sh copies the
# tracked config into $LFS/sources before this script runs).
#
# NB: cd before rm: the chroot drops us in the caller's CWD, so the rm must
# happen with an absolute CWD for the relative path to hit the stale tree
# (same as the mutter_gir/gjs/gnome-shell scripts).
cd /sources
rm -rf pizlonated-linux

# --- the part2:636-651 kernel block, verbatim -------------------------------

tar -xf pizlonated-linux.tar.gz
cd pizlonated-linux
make CC=/yolo/bin/gcc HOSTCC="/usr/bin/gcc -Wno-unknown-warning-option" mrproper
cp -v ../linux-config-6.10.5 .config
make CC=/yolo/bin/gcc HOSTCC="/usr/bin/gcc -Wno-unknown-warning-option"
make CC=/yolo/bin/gcc HOSTCC="/usr/bin/gcc -Wno-unknown-warning-option" modules_install
cp -v arch/x86/boot/bzImage /boot/vmlinuz-6.10.5-lfs-12.2
cp -v System.map /boot/System.map-6.10.5
cp -v .config /boot/config-6.10.5
cp -r Documentation -T /usr/share/doc/linux-6.10.5
install -v -m755 -d /etc/modprobe.d
cat > /etc/modprobe.d/usb.conf << "EOF"
# Begin /etc/modprobe.d/usb.conf
install ohci_hcd /sbin/modprobe ehci_hcd ; /sbin/modprobe -i ohci_hcd ; true
install uhci_hcd /sbin/modprobe ehci_hcd ; /sbin/modprobe -i uhci_hcd ; true
# End /etc/modprobe.d/usb.conf
EOF

# --- gates --------------------------------------------------------------------

echo "=== gate: the config that was installed ==="
grep -E "^CONFIG_MAC80211=|^CONFIG_MAC80211_HWSIM=|^CONFIG_IWLWIFI=|^CONFIG_IWLDVM=|^CONFIG_IWLMVM=|^CONFIG_CFG80211=|^CONFIG_CFG80211_REQUIRE_SIGNED_REGDB=|^CONFIG_CFG80211_USE_KERNEL_REGDB_KEYS=|^CONFIG_RFKILL=|^CONFIG_FW_LOADER=|^CONFIG_E100=|^CONFIG_E1000=|^CONFIG_E1000E=|^CONFIG_IGC=|^CONFIG_R8169=|^CONFIG_TIGON3=" /boot/config-6.10.5
for sym in CFG80211 MAC80211 IWLWIFI IWLMVM IWLDVM E100 E1000 E1000E IGC R8169 TIGON3 MAC80211_HWSIM
do
    test `grep -c "^CONFIG_$sym=m$" /boot/config-6.10.5` -eq 1
done
grep -q "^CONFIG_RFKILL=y$" /boot/config-6.10.5
grep -q "^CONFIG_FW_LOADER=y$" /boot/config-6.10.5

echo "=== gate: the hwsim module was built and installed ==="
test -e /lib/modules/6.10.5/kernel/drivers/net/wireless/virtual/mac80211_hwsim.ko
ls -la /lib/modules/6.10.5/kernel/drivers/net/wireless/virtual/

echo "=== gate: modules.dep knows mac80211_hwsim (depmod ran in modules_install) ==="
grep -q "mac80211_hwsim" /lib/modules/6.10.5/modules.dep
grep "mac80211_hwsim" /lib/modules/6.10.5/modules.dep

echo "=== gate: the WiFi stack is modular (udev coldplug loads it post-rootfs) ==="
for ko in kernel/net/wireless/cfg80211.ko \
          kernel/net/mac80211/mac80211.ko \
          kernel/drivers/net/wireless/intel/iwlwifi/iwlwifi.ko \
          kernel/drivers/net/wireless/intel/iwlwifi/mvm/iwlmvm.ko \
          kernel/drivers/net/wireless/intel/iwlwifi/dvm/iwldvm.ko
do
    test -e /lib/modules/6.10.5/$ko
    ls -la /lib/modules/6.10.5/$ko
done
grep -q "iwlwifi.ko" /lib/modules/6.10.5/modules.dep
grep -E "iwlwifi|cfg80211|mac80211" /lib/modules/6.10.5/modules.dep

echo "=== gate: iwlwifi is no longer builtin (that was the Dell's early-probe bug) ==="
test `grep -c "iwlwifi" /lib/modules/6.10.5/modules.builtin` -eq 0
test `grep -c "cfg80211" /lib/modules/6.10.5/modules.builtin` -eq 0
test `grep -c "mac80211" /lib/modules/6.10.5/modules.builtin` -eq 0

echo "=== gate: the Ethernet drivers are modular ==="
for ko in kernel/drivers/net/ethernet/intel/e100.ko \
          kernel/drivers/net/ethernet/intel/e1000/e1000.ko \
          kernel/drivers/net/ethernet/intel/e1000e/e1000e.ko \
          kernel/drivers/net/ethernet/intel/igc/igc.ko \
          kernel/drivers/net/ethernet/realtek/r8169.ko \
          kernel/drivers/net/ethernet/broadcom/tg3.ko
do
    test -e /lib/modules/6.10.5/$ko
    ls -la /lib/modules/6.10.5/$ko
done
grep -q "e1000.ko" /lib/modules/6.10.5/modules.dep
grep -E "e100|r8169|tg3" /lib/modules/6.10.5/modules.dep

echo "=== gate: the iwlwifi ucode manifest moved to iwlwifi.ko (what the firmware stage's union manifest reads) ==="
KO_IW=`tr '\0' '\n' < /lib/modules/6.10.5/kernel/drivers/net/wireless/intel/iwlwifi/iwlwifi.ko | grep -a -o '^firmware=iwlwifi-[A-Za-z0-9-]*\.ucode$' | sed 's/^firmware=//' | sort -u`
echo "$KO_IW" | wc -l
echo "$KO_IW" | head -5
test `echo "$KO_IW" | wc -l` -ge 50
test `tr '\0' '\n' < /lib/modules/6.10.5/modules.builtin.modinfo | grep -a -o '^iwlwifi\.firmware=[^ ]*$' | wc -l` -eq 0

echo "=== gate: the BE201 (Dell Latitude 7350 WiFi) PCI alias is visible to kmod ==="
# kmod's depmod writes the device id in upper-case hex (d0000272B); match
# case-insensitively so the gate survives kmod version drift
grep -qi "pci:v00008086d0000272b" /lib/modules/6.10.5/modules.alias
grep -i "pci:v00008086d0000272b" /lib/modules/6.10.5/modules.alias | head -3

echo "postlc3 kernel rebuild: ALL GATES GREEN"

# --- cleanup: part2 removes the extracted tree after its perf block; this
# drop-in re-runs only the kernel block, so the cleanup rides here instead
# (keep the /sources snapshot small; the tarball stays).
cd /sources
rm -rf pizlonated-linux
hash -r