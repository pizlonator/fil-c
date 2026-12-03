#!/bin/bash

set -e
set -x

ulimit -c unlimited

# The firmware.
#
# /lib/firmware is what the kernel's request_firmware() serves from.  The
# drivers disagree about the layout: the iwlwifi driver walks
# fw_name_pre-api.ucode FLAT in /lib/firmware -- see
# pizlonated-linux/drivers/net/wireless/intel/iwlwifi/iwl-drv.c:246-263, no
# subdirectory, walking DOWN from ucode_api_max to ucode_api_min per
# family -- while the i915 GPU driver requests its files by SUBDIRECTORY:
# its MODULE_FIRMWARE() declarations are "i915/<name>" and
# request_firmware() serves them relative to /lib/firmware, so the GPU
# firmware must land in /lib/firmware/i915/.  An FLAT /lib/firmware install
# leaves the GPU WEDGED: the dmesg failure mode is DMC load failed, GuC
# init failed, "Failed to initialize GPU, declaring it wedged!" (that is
# the Meteor Lake Dell Latitude 7350).  The MANIFEST is UNIFIED over
# builtin AND modular drivers: builtin declarations live in
# /lib/modules/6.10.5/modules.builtin.modinfo ("<modname>.firmware=<path>"
# records), modular ones in each installed .ko's .modinfo section (plain
# "firmware=<path>" records -- same NUL separation, so the same tr+grep
# trick reads both).  Since the WiFi and Ethernet drivers went modular (see
# build_postlc3_chroot_project_kernel.sh), the iwlwifi/cfg80211/mac80211
# declarations live ONLY on the .ko side -- a builtin-only manifest would
# silently install ZERO WiFi firmware.  The union of both sources is the
# declared firmware set: exactly the paths the drivers hand to
# request_firmware().
#
# 1. linux-firmware-20241017 (the LFS-12.2-era snapshot): the iwlwifi ucode
#    files are FLAT in the tarball root; the i915 files are under i915/ in
#    the tarball and install to /lib/firmware/i915/, preserving the
#    subdirectory the driver requests.  We do NOT install all 379MB of it --
#    the manifest drives the selection:
#    - the iwlwifi ucode declarations (iwlwifi-<flavor>-<api>.ucode, now
#      declared by the iwlwifi.ko that udev loads post-rootfs) are stripped
#      of their trailing -api.ucode to get the family prefixes
#      (iwlwifi-cc-a0-, iwlwifi-so-a0-gf-a0-, ...), and every published API
#      version of each family installs, plus the family's .pnvm files
#      (iwlwifi-so-a0-gf-a0.pnvm -- no api suffix, so the pnvm glob uses the
#      family stem without the trailing dash).  This is future-proof: a
#      kernel config change that adds/removes a WiFi driver (builtin OR
#      modular) automatically widens/narrows the firmware set.
#    - every OTHER declared path installs per-path, preserving the declared
#      layout: i915/<name>.bin (43 of them in 6.10.5 -- the dmc/guc/huc/gsc
#      .bin files from skl through mtl plus xe2lpd), plus the now-modular
#      Ethernet drivers' small ucode sets (r8169's rtl_nic/*.fw, tg3's
#      tigon/*.bin, e100's e100/*.bin).  The amdgpu/ and nvidia/ trees are
#      the ONE exception: the builtin amdgpu + nouveau GPU drivers declare
#      ~970 files (~154MB) between them and this platform is Intel
#      graphics, so that dead weight is skipped (the same minimal-subset
#      policy as always).  Anything declared with no published file logs as
#      UNCOVERED -- notably cfg80211's regulatory.db(.p7s), which is
#      DECLARED by the cfg80211 module but comes from the wireless-regdb
#      PACKAGE installed below, not from linux-firmware.
#    Plus LICENCE.iwlwifi_firmware (the redistribution requirement).
# 2. wireless-regdb-master-2024-10-07: regulatory.db + regulatory.db.p7s,
#    FLAT in /lib/firmware.  REQUIRED: CONFIG_CFG80211_REQUIRE_SIGNED_REGDB=y
#    + CONFIG_CFG80211_USE_KERNEL_REGDB_KEYS=y mean cfg80211 wants this db at
#    runtime, signature checked against the keys embedded in the kernel
#    (net/wireless/certs/sforshee.hex + wens.hex in 6.10.5); the wens repo
#    snapshot is wens-signed, so it validates.  Since the 2026-11-22 projeny
#    conversion the regdb comes from pizlonated-wireless-regdb.tar.gz (the
#    pizlonated-wireless-regdb/ checkout of projects/wireless-regdb.projeny;
#    the git-tracked pizlix/wireless-regdb-master-2024-10-07.tar.gz is
#    gone) -- same bytes, see the projeny file's blake3.
#
# The inputs are staged in /sources by build_postlc3.sh: the linux-firmware
# tarball (downloaded by build_postlc3_sub1_packaging.sh with sha256
# verification) and pizlonated-wireless-regdb.tar.gz (packaged by
# build_postlc3_sub1_packaging.sh from projects/wireless-regdb.projeny,
# whose blake3 pins the exact snapshot bytes).  The extracted trees are
# deleted after the install so the stage snapshot stays small (the tarballs
# stay in /sources; the installed subset is ~178MB: iwlwifi + i915 + regdb
# + the Ethernet drivers' small ucode sets).

cd /sources
rm -rf linux-firmware-20241017 pizlonated-wireless-regdb

tar -xf linux-firmware-20241017.tar.xz
tar -xf pizlonated-wireless-regdb.tar.gz

test -d linux-firmware-20241017
test -d pizlonated-wireless-regdb
test -e pizlonated-wireless-regdb/regulatory.db
test -e pizlonated-wireless-regdb/regulatory.db.p7s
test -e /lib/modules/6.10.5/modules.builtin.modinfo

# --- the unified manifest (builtin + modular) --------------------------------

# 1. the builtin side: "<modname>.firmware=<path>" records in
#    modules.builtin.modinfo (i915, amdgpu, nouveau still live here)
tr '\0' '\n' < /lib/modules/6.10.5/modules.builtin.modinfo \
    | grep -a -o '^[A-Za-z0-9_.-]*\.firmware=[^ ]*$' \
    | sed 's/^[^=]*\.firmware=//' \
    | sort -u > /sources/declared-firmware-builtin.txt

# 2. the modular side: plain "firmware=<path>" records in each installed
#    .ko's .modinfo section (the .modinfo strings are NUL-separated inside
#    the .ko, so the same tr+grep trick reads the binary).  After the
#    modular WiFi/Ethernet switch this side carries iwlwifi's ucode names
#    and cfg80211's regulatory.db -- the declarations a builtin-only
#    manifest would lose.
find /lib/modules/6.10.5 -name '*.ko' -type f | sort | while read -r ko
do
    tr '\0' '\n' < "$ko" \
        | grep -a -o '^firmware=[^ ]*$' \
        | sed 's/^firmware=//'
done > /sources/declared-firmware-modular.txt

# 3. the union: every firmware path any driver (builtin or modular) hands
#    to request_firmware()
cat /sources/declared-firmware-builtin.txt /sources/declared-firmware-modular.txt \
    | sort -u > /sources/declared-firmware.txt

echo "=== the unified firmware manifest (builtin + modular union) ==="
echo "builtin declarations: $(wc -l < /sources/declared-firmware-builtin.txt)"
echo "modular declarations: $(wc -l < /sources/declared-firmware-modular.txt)"
echo "union of declared paths: $(wc -l < /sources/declared-firmware.txt)"

# 4. the iwlwifi family prefixes among the declared paths.  The ucode
#    declarations are iwlwifi.ko's now (cfg/*.c all compile into the
#    iwlwifi module), and the union manifest catches them from the .ko side;
#    the families are the same ones the builtin manifest used to name.
grep -a '^iwlwifi-[A-Za-z0-9-]*\.ucode$' /sources/declared-firmware.txt \
    | sed 's/-[0-9][0-9]*\.ucode$/-/' \
    | sort -u > /sources/iwlwifi-prefixes.txt

echo "=== the family prefixes (one per iwlwifi/dvm/mvm driver flavor) ==="
wc -l /sources/iwlwifi-prefixes.txt
cat /sources/iwlwifi-prefixes.txt

mkdir -v -p /lib/firmware
cp -v -a linux-firmware-20241017/LICENCE.iwlwifi_firmware /lib/firmware/

# 5. every ucode + pnvm file of those families (all API versions: the
#    driver walks fw_name_pre-api.ucode from api_max down to api_min).
#    pnvm files have NO api suffix in their names (iwlwifi-so-a0-gf-a0.pnvm,
#    not iwlwifi-so-a0-gf-a0-84.pnvm), so the pnvm glob uses the family stem
#    without the trailing dash.
UCODES=0
PNVM=0
UNCOVERED=""
while read -r prefix
do
    stem=${prefix%-}
    if cp -a linux-firmware-20241017/${prefix}*.ucode /lib/firmware/ 2>/dev/null
    then
        UCODES=$((UCODES+1))
    else
        # Published linux-firmware snapshots have no files at all for the
        # never-released a0-stepping Wi-Fi 7 families (bz-/sc-/ma-a0, the
        # -90 API steps) and for the steppings 6.10.5's driver tables do
        # not declare (so-a0-gf4-a0 shares the gf-a0 ucode; Qu-c0-jf-b0,
        # bz-b0); zero files for such a prefix is expected, not fatal.
        UNCOVERED="$UNCOVERED $prefix"
    fi
    if cp -a linux-firmware-20241017/${stem}*.pnvm /lib/firmware/ 2>/dev/null
    then
        PNVM=$((PNVM+1))
    fi
done < /sources/iwlwifi-prefixes.txt

# 6. the regulatory database (wens-signed; the kernel's embedded wens.hex
#    key validates it at reg-set time)
cp -v -a pizlonated-wireless-regdb/regulatory.db /lib/firmware/
cp -v -a pizlonated-wireless-regdb/regulatory.db.p7s /lib/firmware/

# 7. every OTHER declared path, per-path, preserving the declared layout:
#    i915/<name>.bin (the GPU firmware the driver requests by subdirectory),
#    the modular Ethernet drivers' rtl_nic/*.fw + tigon/*.bin + e100/*.bin,
#    and cfg80211's bare regulatory.db(.p7s) declarations -- UNCOVERED here,
#    because those come from the wireless-regdb PACKAGE (step 6 above), not
#    from linux-firmware.  The amdgpu/ + nvidia/ GPU trees are skipped (see
#    the header).
I915=0
OTHER=0
I915_UNCOVERED=""
OTHER_UNCOVERED=""
mkdir -v -p /lib/firmware/i915
grep -a -v -e '^iwlwifi-' -e '^amdgpu/' -e '^nvidia/' \
    /sources/declared-firmware.txt > /sources/other-firmware.txt

echo "=== the non-iwlwifi declared paths (installed per-path, declared layout) ==="
wc -l /sources/other-firmware.txt
cat /sources/other-firmware.txt

while read -r path
do
    dir=`dirname "$path"`
    mkdir -p /lib/firmware/$dir
    if cp -a linux-firmware-20241017/$path /lib/firmware/$dir/ 2>/dev/null
    then
        case "$path" in
        i915/*) I915=$((I915+1)) ;;
        *) OTHER=$((OTHER+1)) ;;
        esac
    else
        case "$path" in
        i915/*)
            # A declared i915 path with no published file would be
            # unexpected (the 20241017 tarball carries all 43); report it,
            # don't fail the stage -- the GPU degrades gracefully without
            # its optional files.
            I915_UNCOVERED="$I915_UNCOVERED $path"
            ;;
        *)
            # regulatory.db + regulatory.db.p7s are DECLARED by the
            # cfg80211 module but are not published in linux-firmware --
            # the wireless-regdb package installed above provides them.
            OTHER_UNCOVERED="$OTHER_UNCOVERED $path"
            ;;
        esac
    fi
done < /sources/other-firmware.txt

# --- gates --------------------------------------------------------------------

echo "=== gate: counts ==="
echo "families with ucode files installed: $UCODES of $(wc -l < /sources/iwlwifi-prefixes.txt)"
echo "families with pnvm files installed:  $PNVM"
if test "x$UNCOVERED" != x
then
    echo "families with NO published firmware (expected for a0-stepping Wi-Fi 7):$UNCOVERED"
fi
echo "ucode files:    `ls /lib/firmware/iwlwifi-*.ucode | wc -l`"
echo "pnvm files:     `ls /lib/firmware/iwlwifi-*.pnvm | wc -l`"
# linux-firmware-20241017 carries 143 ucode + 7 pnvm iwlwifi files; the
# manifest-driven selection installs exactly the families the drivers
# declare: 121 ucode files across 35 families (the tarball's other
# 22 ucode files belong to families the 6.10.5 manifest does not declare --
# iwlegacy 3945/4965, Qu-c0-jf-b0, bz-b0-fm-c0, and so-a0-gf4-a0, which
# shares the gf-a0 ucode) plus 5 pnvm files (bz-b0-fm-c0.pnvm and
# so-a0-gf4-a0.pnvm are for undeclared families).  The same families come
# from the .ko side now that the WiFi stack is modular, so the ucode SET is
# unchanged.  The gates have slack so a kernel config change that adds a
# driver widens the install instead of failing the stage.
test `ls /lib/firmware/iwlwifi-*.ucode | wc -l` -ge 115
test `ls /lib/firmware/iwlwifi-*.pnvm | wc -l` -ge 5
test "$UCODES" -ge 30
test "$PNVM" -ge 4

echo "=== gate: the manifest still sees the iwlwifi declarations (now from the .ko side) ==="
# THE regression this unified manifest guards against: when the WiFi stack
# went modular (build_postlc3_chroot_project_kernel.sh), the iwlwifi ucode
# declarations LEFT modules.builtin.modinfo -- if the manifest only read
# the builtin side, the ucode selection above would silently shrink to
# zero and every iwlwifi firmware fetch would fail with -ENOENT.  The
# declarations must now come from iwlwifi.ko's .modinfo, and the union
# manifest must still carry them.
BUILTIN_IW=`tr '\0' '\n' < /lib/modules/6.10.5/modules.builtin.modinfo \
    | grep -a -o '^iwlwifi\.firmware=[^ ]*$' | wc -l`
KO_IW=`tr '\0' '\n' < /lib/modules/6.10.5/kernel/drivers/net/wireless/intel/iwlwifi/iwlwifi.ko \
    | grep -a -o '^firmware=iwlwifi-[A-Za-z0-9-]*\.ucode$' \
    | sed 's/^firmware=//' | sort -u | wc -l`
MANIFEST_IW=`grep -a -o '^iwlwifi-[A-Za-z0-9-]*\.ucode$' /sources/declared-firmware.txt | wc -l`
echo "builtin-side iwlwifi declarations: $BUILTIN_IW (0 since the modular switch)"
echo "iwlwifi.ko declarations:           $KO_IW (57 names)"
echo "manifest iwlwifi ucode paths:      $MANIFEST_IW"
test "$BUILTIN_IW" -eq 0
test "$KO_IW" -ge 50
test "$MANIFEST_IW" -ge 50

echo "=== gate: the regulatory db ==="
ls -la /lib/firmware/regulatory.db /lib/firmware/regulatory.db.p7s
test -e /lib/firmware/regulatory.db
test -e /lib/firmware/regulatory.db.p7s
head -c 2 /lib/firmware/regulatory.db; echo " <- regdb magic (op)"; true

echo "=== gate: the AX200/AX210-era families, spot check ==="
test -e /lib/firmware/iwlwifi-cc-a0-50.ucode
test -e /lib/firmware/iwlwifi-so-a0-jf-b0-77.ucode
test -e /lib/firmware/iwlwifi-so-a0-hr-b0-89.ucode
test -e /lib/firmware/iwlwifi-so-a0-gf-a0-89.ucode
test -e /lib/firmware/iwlwifi-gl-c0-fm-c0-90.ucode
test -e /lib/firmware/iwlwifi-QuZ-a0-hr-b0-77.ucode

echo "=== gate: the i915 GPU firmware (Meteor Lake needs mtl_*) ==="
echo "declared i915 firmware paths:    `grep -a -c '^i915/' /sources/declared-firmware.txt`"
echo "i915 paths with files installed: $I915"
if test "x$I915_UNCOVERED" != x
then
    echo "declared i915 paths with NO published firmware (expected zero):$I915_UNCOVERED"
fi
echo "i915 files: `ls /lib/firmware/i915 | wc -l`"
# linux-firmware-20241017 carries every declared i915 file (~10.7MB); the
# count gate has slack so a kernel config change that adds a driver widens
# the install instead of failing the stage (same slack policy as iwlwifi).
test `ls /lib/firmware/i915 | wc -l` -ge 40
test -e /lib/firmware/i915/mtl_dmc.bin
test -e /lib/firmware/i915/mtl_guc_70.bin
test -e /lib/firmware/i915/mtl_huc_gsc.bin
test -e /lib/firmware/i915/mtl_gsc_1.bin

echo "=== gate: the other declared paths (modular Ethernet drivers' ucode) ==="
echo "non-iwlwifi/amdgpu/nvidia declared paths: $(wc -l < /sources/other-firmware.txt)"
echo "installed:                                $OTHER"
if test "x$OTHER_UNCOVERED" != x
then
    # expected: cfg80211's regulatory.db + regulatory.db.p7s (wireless-regdb
    # package, installed above)
    echo "declared paths with NO published firmware (expected: the regdb pair):$OTHER_UNCOVERED"
fi
test -e /lib/firmware/rtl_nic/rtl8168g-3.fw
test -e /lib/firmware/tigon/tg3.bin
test -e /lib/firmware/e100/d101m_ucode.bin

echo "=== gate: total size ==="
du -sm /lib/firmware
# ~178MB: 121 ucode + 5 pnvm + 43 i915 files + the regdb pair + the
# Ethernet drivers' small ucode sets (rtl_nic + tigon + e100); the ~195MB
# estimate covered the full 150-file iwlwifi set, 22+2 files of which
# belong to families the kernel manifest does not declare (see the counts
# gate above).
test `du -sm /lib/firmware | cut -f1` -ge 150

echo "=== gate: every file is world-readable (request_firmware runs as the loading task) ==="
# all of /lib/firmware: the iwlwifi ucode + pnvm, the i915 files, the
# regdb pair, and the modular drivers' ucode trees (rtl_nic/tigon/e100)
find /lib/firmware -type f ! -perm -004 | head
test `find /lib/firmware -type f ! -perm -004 | wc -l` -eq 0

# --- cleanup (keep the snapshot small) ----------------------------------------

cd /sources
rm -rf linux-firmware-20241017 pizlonated-wireless-regdb /sources/declared-firmware.txt /sources/declared-firmware-builtin.txt /sources/declared-firmware-modular.txt /sources/iwlwifi-prefixes.txt /sources/other-firmware.txt
hash -r

echo "postlc3 firmware: ALL GATES GREEN"