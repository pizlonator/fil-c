/* Fil-C: minimal reproduction of the epiphany "save password" panic
 * (filc safety error: cannot free mmap object ... egg-secure-memory.c:1202
 * egg_secure_free_full).
 *
 * The egg secure-memory code is compiled into several pizlix libraries that
 * all export the same pizlonated_egg_* symbols (upstream hides them with the
 * "local: *" catch-all in the gck/gcr version scripts, but the Fil-C
 * pizlonated* wildcard re-exports them).  Under the Fil-C toolchain some
 * intra-library egg call sites bind directly to the local copy while others
 * go through the PLT and get interposed by the first-loaded library, so an
 * allocation made from library A's secure pool gets freed by library B's
 * egg_secure_free_full, which does not know the block; the g_realloc(p, 0)
 * "free" fallback then runs on a pointer inside A's mmap'd block and Fil-C
 * refuses to free an mmap object.
 *
 * Link order matters: -lgck-2 before -lsecret-1 makes libgck-2.so.2 the
 * first-loaded definer of the egg symbols, exactly like the epiphany process
 * (libgck-2 is a dependency of libgcr-4, which loads before libsecret).
 * egg_hkdf_perform allocates its 32-byte scratch buffer from libsecret's own
 * egg copy (direct-bound call) and frees it through a PLT-bound
 * egg_secure_free_full that lands in libgck-2's copy -> lookup miss ->
 * g_realloc(mmap-backed pointer, 0) -> panic.
 *
 * After the fix (the egg symbols hidden again in each library), the buffer is
 * allocated and freed consistently inside libsecret's copy and this program
 * exits 0.
 */

#include <string.h>
#include <stdio.h>

extern int egg_hkdf_perform (const char *hash_algo, const void *input, unsigned long n_input,
                             const void *salt, unsigned long n_salt, const void *info,
                             unsigned long n_info, void *output, unsigned long n_output);

int
main (void)
{
	unsigned char out[32];
	const char *ikm = "repro ikm material for the egg secure pool";
	int ok;

	ok = egg_hkdf_perform ("sha256", ikm, strlen (ikm), NULL, 0, NULL, 0, out, sizeof (out));
	printf ("egg hkdf ok=%d\n", ok);
	return ok ? 0 : 1;
}
