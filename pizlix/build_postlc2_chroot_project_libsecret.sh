#!/bin/bash

set -e
set -x

# libsecret 0.21.4 -- the Secret Service client library.  Built from the
# pizlonated tarball (package-source.sh over the tracked
# projects/libsecret-0.21.4 checkout), not the pristine libsecret-0.21.4
# tarball.  The build recipe mirrors the libsecret stanza in
# build_postlc2_sub2_chroot.sh (same meson flags), and this script adds the
# gates for the Fil-C fix.
#
# Fil-C fix (projects/libsecret-0.21.4/libsecret/meson.build):
# - -Wl,-Bsymbolic-functions on libsecret-1.so.0: bind libsecret's internal
#   function references to its own definitions.  The egg secure-memory code
#   (also compiled into libgck-2/libgcr-4/libgck-1/libgcr-base-3) keeps
#   per-copy static state (the all_blocks list of mmap'd secure blocks),
#   while the egg_*/SECMEM_* symbols are exported for consumers to share
#   this library's pool.  Under the Fil-C toolchain some intra-library egg
#   call sites bind directly while others stay PLT-preemptible; with several
#   egg-defining libraries loaded (epiphany: libgck-2.so.2 before
#   libsecret-1.so.0), libsecret's HKDF scratch buffer was allocated from
#   libsecret's pool but freed through a PLT-bound egg_secure_free_full that
#   landed in libgck-2's copy, whose all_blocks does not know the block: the
#   EGG_SECURE_GLOBALS.fallback(memory, 0) fallback ran g_realloc(memory, 0)
#   on a pointer inside libsecret's mmap'd 16KB secure block and Fil-C
#   refused to free an mmap object (the save-password popup panic).
#   -Bsymbolic-functions makes libsecret's egg code allocate and free
#   consistently within its own pool regardless of load order.  The gcr-4
#   and gcr-3 packages hide their egg copies instead (-fvisibility=hidden on
#   their egg static libraries), which removes their interposition surface
#   entirely; libsecret keeps its egg exports because its API hands out
#   egg_secure memory (secret_value_new_full(..., egg_secure_free) and
#   _secret_value_unref_to_password -- the test suite exercises exactly
#   that), so its consumers must keep resolving egg from libsecret.

cd /sources
rm -rf pizlonated-libsecret
tar -xf pizlonated-libsecret.tar.gz
cd pizlonated-libsecret
# Cannot use the name "build" because there's already a directory by that name in the libsecret
# distro.
mkdir -v bld
cd bld
meson setup .. --prefix=/usr --buildtype=debugoptimized -D gtk_doc=false -D crypto=gnutls -D vapi=false -D manpage=false
ninja
ninja install
cd ../..
rm -rf pizlonated-libsecret
hash -r

# --- gates ---------------------------------------------------------------------

echo "=== gate: the library is installed and fresh ==="
test -e /usr/lib/libsecret-1.so.0.0.0
ls -la /usr/lib/libsecret-1.so.0.0.0

echo "=== gate: the egg symbols are still exported (upstream behavior; consumers share this library's pool) ==="
nm -D --defined-only /usr/lib/libsecret-1.so.0 | grep -q pizlonated_egg_secure_free_full
nm -D --defined-only /usr/lib/libsecret-1.so.0 | grep -q pizlonated_egg_hkdf_perform
echo "egg exports present: good"

echo "=== gate: libsecret's internal egg calls bind locally (the Fil-C fix: -Wl,-Bsymbolic-functions) ==="
# With the fix there must be no runtime-binding JUMP_SLOT relocation left for
# the egg function aliases: -Bsymbolic-functions binds them to this library's
# own definitions at link time, so allocation and free always run against the
# same secure pool no matter which other egg-defining library is loaded.
if readelf -r /usr/lib/libsecret-1.so.0 | grep JUMP_SLOT | grep -q egg_secure; then
    echo "FATAL: libsecret still has interposable PLT bindings for egg_secure_*" >&2
    readelf -r /usr/lib/libsecret-1.so.0 | grep JUMP_SLOT | grep egg_secure >&2
    exit 1
fi
echo "no interposable egg_secure_* bindings: good"

echo "=== gate: the public API and its pizlonated_ aliases are intact ==="
nm -D --defined-only /usr/lib/libsecret-1.so.0 | grep -q pizlonated_secret_password_lookup_sync
nm -D --defined-only /usr/lib/libsecret-1.so.0 | grep -q pizlonated_secret_service_get_sync
nm -D --defined-only /usr/lib/libsecret-1.so.0 | grep -q pizlonated_egg_hkdf_perform
echo "public API intact"

echo "=== gate: secret-tool exists and links libsecret (the round-trip needs a session bus; the boot test covers it) ==="
test -x /usr/bin/secret-tool
ldd /usr/bin/secret-tool | grep -q libsecret-1
echo "secret-tool: ok"

echo "=== gate: ldd clean ==="
if ldd /usr/lib/libsecret-1.so.0 2>&1 | grep -q 'not found'; then
    echo "FATAL: libsecret has unresolved shared libraries:" >&2
    ldd /usr/lib/libsecret-1.so.0 | grep 'not found' >&2
    exit 1
fi
echo "ldd: clean"

hash -r

echo "postlc2 libsecret: ALL GATES GREEN"
