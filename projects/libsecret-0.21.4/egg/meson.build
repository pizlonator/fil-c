libegg_sources = [
  'egg-hex.c',
  'egg-secure-memory.c',
  'egg-unix-credentials.c',
  'egg-buffer.c',
  'egg-testing.c',
]

libegg_deps = [
  glib_deps,
]

if with_crypto
  libegg_sources += [
    'egg-dh.c',
  ]

  if with_gcrypt
    libegg_sources += [
      'egg-dh-libgcrypt.c',
      'egg-hkdf-libgcrypt.c',
      'egg-keyring1-libgcrypt.c',
      'egg-libgcrypt.c',
    ]
  elif with_gnutls
    libegg_sources += [
      'egg-dh-gnutls.c',
      'egg-hkdf-gnutls.c',
      'egg-keyring1-gnutls.c',
    ]
  endif

  libegg_deps += crypto_deps
endif

if get_option('tpm2')
  libegg_sources += [
    'egg-tpm2.c',
  ]

  libegg_deps += tss2_deps
endif

# Fil-C: egg-secure-memory.c gets its own static library (libegg_secure).
# libsecret-1.so.0 links both, and keeps the egg_secure_* symbols exported so
# that consumers share libsecret's one secure pool (upstream behavior: the
# egg_* symbols are exported, and the API hands out egg_secure memory via
# secret_value_new_full(..., egg_secure_free) and
# _secret_value_unref_to_password).  Consumers of libsecret_dep (the
# libsecret test binaries) link libegg but NOT libegg_secure: under the
# Fil-C toolchain the pizlonated build binds some intra-library egg call
# sites directly to the local copy, so a consumer carrying its own copy of
# egg-secure-memory.c (its own all_blocks list) while libsecret allocates
# from libsecret's pool would free a foreign-pool pointer --
# egg_secure_free_full misses the block lookup, the
# EGG_SECURE_GLOBALS.fallback(memory, 0) fallback runs g_realloc(memory, 0)
# on a pointer inside the other copy's mmap'd secure block, and Fil-C
# refuses to free an mmap object (libsecret's own test-value did exactly
# that).  Resolving the egg_secure_* symbols from libsecret-1.so.0 keeps one
# consistent pool per process, which is what upstream's export-based design
# intends.
libegg_secure_sources = ['egg-secure-memory.c']
libegg_rest_sources = []
foreach _s : libegg_sources
  if _s != 'egg-secure-memory.c'
    libegg_rest_sources += [_s]
  endif
endforeach

libegg_secure = static_library('egg-secure',
  libegg_secure_sources,
  dependencies: libegg_deps,
  include_directories: [config_h_dir, build_dir],
)

libegg = static_library('egg',
  libegg_rest_sources,
  dependencies: libegg_deps,
  c_args: [
    '-D_GNU_SOURCE',
  ],
  include_directories: [config_h_dir, build_dir],
)

# Tests
test_names = [
  'test-hex',
  'test-secmem',
]

if with_crypto
  test_names += [
    'test-dh',
    'test-hkdf',
  ]
endif

if get_option('tpm2')
  test_names += [
    'test-tpm2',
  ]
endif

foreach _test : test_names

  test_bin = executable(_test,
    '@0@.c'.format(_test),
    dependencies: libegg_deps,
    link_with: [libegg, libegg_secure],
    include_directories: config_h_dir,
  )

  test(_test, test_bin,
    suite: 'libegg',
  )
endforeach
