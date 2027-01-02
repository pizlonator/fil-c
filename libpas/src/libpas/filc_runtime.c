/*
 * Copyright (c) 2023-2026 Epic Games, Inc. All Rights Reserved.
 * Copyright (c) 2026 Filip Pizlo. All Rights Reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY FILIP PIZLO ``AS IS'' AND ANY
 * EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL FILIP PIZLO OR
 * CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
 * EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
 * PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
 * PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY
 * OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE. 
 */

#include "pas_config.h"

#if LIBPAS_ENABLED

#include "filc_runtime.h"

#if PAS_ENABLE_FILC

#if PAS_COSMO
/* The libpas Makefile defines _COSMO_SOURCE in cosmo mode, so cosmo's
   libc/dce.h gives us IsWindows(): cosmo's yolo boot sets the __hostos
   object to _HOSTWINDOWS when the process boots on Windows, and to
   _HOSTLINUX on ELF OSes.  libpas is yolo (non-pizlonated) code, so this
   reads the same __hostos object that the boot wrote. */
#include <libc/dce.h>
static inline bool filc_running_on_windows(void)
{
    return !!IsWindows();
}
#endif /* PAS_COSMO */

#include "bmalloc_heap.h"
#include "bmalloc_heap_config.h"
#include "filc_dump_heap.h"
#include "filc_dump_stacks.h"
#include "filc_native.h"
#include "filc_runtime_inlines.h"
#include "filc_sampling_profiler.h"
#include "filc_setproctitle.h"
#include "fugc.h"
#include "pas_hashtable.h"
#include "pas_scavenger.h"
#include "pas_status_reporter.h"
#include "pas_string_stream.h"
#include "pas_thread_local_cache.h"
#include "pas_utils.h"
#include "verse_heap_inlines.h"
#include <ctype.h>
#include <termios.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/uio.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <signal.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/un.h>
#include <netdb.h>
#include <sys/resource.h>
#include <sys/utsname.h>
#include <sys/time.h>
#include <sys/times.h>
#include <sys/wait.h>
#include <sys/mman.h>
#include <poll.h>
#include <sys/file.h>
#include <sys/sendfile.h>
#include <futex_calls.h>
#include <dirent.h>
#include <sys/random.h>
#if !PAS_COSMO
/* The cosmo flavor doesn't provide these Linux-only system call surfaces at
   all; the zsys_* forwarders for them panic under PAS_COSMO (see below), so
   the headers aren't needed there and don't even exist in yolocosmo. */
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/xattr.h>
#include <sys/signalfd.h>
#include <sys/swap.h>
#ifdef __x86_64__
#include <sys/io.h>
#endif
#include <sys/personality.h>
#include <sys/fsuid.h>
#include <sys/inotify.h>
#include <sys/klog.h>
#include <sys/timerfd.h>
#include <sys/quota.h>
#include <sys/timex.h>
#endif /* !PAS_COSMO */
#include <sys/sysinfo.h>
#include <sched.h>
#include <sys/prctl.h>
#include <linux/landlock.h>
#include <sys/syscall.h>
#include <linux/perf_event.h>
#include <linux/hw_breakpoint.h>
#include <linux/seccomp.h>
#include <linux/filter.h>
#if !PAS_COSMO
/* SysV IPC surfaces don't exist in cosmo; the zsys_* forwarders for them
   panic under PAS_COSMO.  (Leaving these includes un-gated would make them
   resolve to whatever <sys/sem.h>-alikes the build host's toolchain has.) */
#include <sys/ipc.h>
#include <sys/sem.h>
#include <sys/shm.h>
#include <sys/msg.h>
#endif /* !PAS_COSMO */
#include <grp.h>
#include <math.h>
#include <sys/mount.h>
#include <sys/statfs.h>
#include <sys/statvfs.h>
#include <sys/reboot.h>
#include <linux/keyctl.h>
#include <fenv.h>
#include <dlfcn.h>

#if PAS_COSMO
/* Cosmo's raw getdents thunk; cosmo's own libc/stdio/dirstream.c declares and
   calls exactly this.  Used by the zsys_getdents forwarder, which backs the
   pizlonated user-side readdir(). */
int sys_getdents(unsigned, void *, unsigned, long *);

/* Cosmo exposes landlock and pivot_root, but only declares landlock_* in
   libc/calls/landlock.h (not in the isystem surface, and that header's type
   definitions collide with <linux/landlock.h>), and declares pivot_root()
   only with _COSMO_SOURCE or _BSD_SOURCE. */
int pivot_root(const char *, const char *);
int landlock_restrict_self(int, unsigned);
int landlock_add_rule(int, int, const void *, unsigned);
int landlock_create_ruleset(const struct landlock_ruleset_attr *, size_t, unsigned);
#endif /* PAS_COSMO */

#if PAS_GLIBC
#include <sys/pidfd.h>
#include <sys/fanotify.h>
#endif

#ifdef __x86_64__
#include <asm/prctl.h>
#endif

#ifndef SYS_statmount
#define SYS_statmount 457
#endif
#ifndef SYS_listmount
#define SYS_listmount 458
#endif

PAS_BEGIN_EXTERN_C;

pas_system_thread_id filc_panicking_thread;

#define DEFINE_LOCK(name)                   \
    pas_system_mutex filc_## name ## _lock; \
    \
    void filc_ ## name ## _lock_lock(void) \
    { \
        pas_system_mutex_lock(&filc_ ## name ## _lock); \
    } \
    \
    void filc_ ## name ## _lock_unlock(void) \
    { \
        pas_system_mutex_unlock(&filc_ ## name ## _lock); \
    } \
    \
    void filc_ ## name ## _lock_assert_held(void) \
    { \
        pas_system_mutex_assert_held(&filc_ ## name ## _lock); \
    } \
    struct filc_dummy

FILC_FOR_EACH_LOCK(DEFINE_LOCK);

PAS_DEFINE_LOCK(filc_global_initialization);
PAS_DEFINE_LOCK(filc_global_variable_roots);

filc_thread* filc_global_initialization_thread;
unsigned  filc_global_initialization_depth;

filc_raw_ptr_array filc_global_initialization_stack_of_stacks = FILC_RAW_PTR_ARRAY_INITIALIZER;

filc_global_initialization_work_item_hash_map filc_global_initialization_map =
    PAS_HASHTABLE_INITIALIZER;

unsigned filc_stop_the_world_count;
pas_system_condition filc_handshake_cond;

filc_thread* filc_first_thread;
pthread_key_t filc_thread_key;
filc_marking_state filc_current_marking_state;

const filc_object filc_free_singleton = {
    .upper = (void*)(&filc_free_singleton + 1),
    .aux = FILC_AUX_CREATE(FILC_OBJECT_FLAG_FREE |
                           FILC_OBJECT_FLAG_GLOBAL |
                           FILC_OBJECT_FLAG_READONLY,
                           NULL)
};

filc_object_array filc_global_variable_roots;
filc_object_array filc_global_variable_root_ptrs;

static bmalloc_type filc_object_array_type = BMALLOC_TYPE_INITIALIZER(1, 1, "filc_object_array_heap");
static bmalloc_type filc_mark_stack_type = BMALLOC_TYPE_INITIALIZER(1, 1, "filc_mark_stack_heap");

pas_heap_ref filc_object_array_heap = BMALLOC_HEAP_REF_INITIALIZER(&filc_object_array_type);
pas_heap_ref filc_mark_stack_heap = BMALLOC_HEAP_REF_INITIALIZER(&filc_mark_stack_type);

void filc_check_user_sigset(filc_ptr ptr, filc_access_kind access_kind)
{
    filc_check_access(ptr, sizeof(sigset_t), access_kind);
}

static void check_user_sigaction(filc_ptr ptr, filc_access_kind access_kind)
{
    filc_check_access(ptr, sizeof(struct sigaction), access_kind);
}

static void construct_thread_payload(filc_thread* thread);

/* NOTE: Unlike most other allocation functions, this does not track the allocated object properly.
   It registers it with the global thread list. But once the thread is started, it will dispose itself
   once done, and remove it from the list. So, it's necessary to track threads after creating them
   somehow, unless it's a thread that cannot be disposed. */
filc_thread* filc_thread_create_with_manual_tracking(filc_thread* my_thread)
{
    static const bool verbose = false;
    if (sizeof(filc_thread) > FILC_THREAD_ALLOCATOR_OFFSET) {
        pas_log("Expected allocator offset to be %u, but base thread size is %zu.\n",
                FILC_THREAD_ALLOCATOR_OFFSET, sizeof(filc_thread));
    }
    PAS_ASSERT(sizeof(filc_thread) <= FILC_THREAD_ALLOCATOR_OFFSET);
    filc_object* thread_object = filc_allocate_special_early(
        FILC_THREAD_SIZE_WITH_ALLOCATORS, FILC_CC_ALIGNMENT, FILC_SPECIAL_TYPE_THREAD);
    filc_thread* thread = (filc_thread*)filc_object_lower(thread_object);
    if (verbose)
        pas_log("created thread: %p, size %zu\n", thread, (size_t)FILC_THREAD_SIZE_WITH_ALLOCATORS);
    PAS_ASSERT(filc_object_for_special_payload(thread) == thread_object);

    construct_thread_payload(thread);
    thread->carrier = thread;
    thread->exec = thread;

    /* The rest of the fields are initialized to zero already. */

    filc_store_barrier(my_thread, filc_object_for_special_payload(thread));
    filc_thread_list_lock_lock();
    thread->next_thread = filc_first_thread;
    thread->prev_thread = NULL;
    if (filc_first_thread)
        filc_first_thread->prev_thread = thread;
    filc_first_thread = thread;
    filc_thread_list_lock_unlock();

    return thread;
}

static void construct_thread_payload(filc_thread* thread)
{
    pas_system_mutex_construct(&thread->lock);
    pas_system_condition_construct(&thread->cond);
    filc_raw_ptr_array_construct(&thread->allocation_roots);
    filc_mark_stack_construct(&thread->mark_stack);
    filc_object_array_construct(&thread->thread_locals);
#if FILC_HAS_FIBER_CONTEXT
    filc_raw_ptr_array_construct(&thread->grey_fibers);
#endif /* FILC_HAS_FIBER_CONTEXT */

    unsigned allocator_index = 0;
    unsigned last_size = UINT_MAX;
#define SIZE_CLASS(size) do { \
        PAS_ASSERT(allocator_index < FILC_THREAD_NUM_ALLOCATORS); \
        PAS_ASSERT((allocator_index << VERSE_HEAP_MIN_ALIGN_SHIFT) <= (size)); \
        PAS_ASSERT(size); \
        PAS_ASSERT(pas_is_aligned((size), VERSE_HEAP_MIN_ALIGN)); \
        verse_local_allocator_construct( \
            filc_thread_allocator(thread, allocator_index), fugc_default_heap, (size), \
            FILC_THREAD_ALLOCATOR_SIZE); \
        last_size = (size); \
        allocator_index++; \
    } while (false)
    SIZE_CLASS(16);
    SIZE_CLASS(16);
    SIZE_CLASS(32);
    SIZE_CLASS(48);
    SIZE_CLASS(64);
    SIZE_CLASS(80);
    SIZE_CLASS(96);
    SIZE_CLASS(128);
    SIZE_CLASS(128);
    SIZE_CLASS(160);
    SIZE_CLASS(160);
    SIZE_CLASS(192);
    SIZE_CLASS(192);
    SIZE_CLASS(224);
    SIZE_CLASS(224);
    SIZE_CLASS(256);
    SIZE_CLASS(256);
    SIZE_CLASS(304);
    SIZE_CLASS(304);
    SIZE_CLASS(304);
    SIZE_CLASS(352);
    SIZE_CLASS(352);
    SIZE_CLASS(352);
    SIZE_CLASS(416);
    SIZE_CLASS(416);
    SIZE_CLASS(416);
    SIZE_CLASS(416);
#undef SIZE_CLASS
    PAS_ASSERT(allocator_index == FILC_THREAD_NUM_ALLOCATORS);
    PAS_ASSERT(last_size == FILC_THREAD_MAX_INLINE_SIZE_CLASS);
}

#if FILC_HAS_FIBER_CONTEXT
/* Creates the execution for a fiber. It is not on the thread list. It is kept alive by the fiber
   contexts that run under it, and by the carrier while it is running. */
static filc_thread* fiber_exec_create(filc_thread* my_thread)
{
    filc_object* thread_object = filc_allocate_special(
        my_thread, FILC_THREAD_SIZE_WITH_ALLOCATORS, FILC_CC_ALIGNMENT, FILC_SPECIAL_TYPE_THREAD);
    filc_thread* exec = (filc_thread*)filc_object_lower(thread_object);
    construct_thread_payload(exec);
    exec->is_fiber_exec = true;
    return exec;
}
#endif /* FILC_HAS_FIBER_CONTEXT */

void filc_thread_undo_create(filc_thread* thread)
{
    PAS_ASSERT(thread->is_stopping || thread->error_starting);
    if (thread->is_stopping) {
        PAS_ASSERT(!thread->error_starting);
        PAS_ASSERT(thread == filc_get_my_thread());
        PAS_ASSERT(thread->state & FILC_THREAD_STATE_ENTERED);
    } else {
        PAS_ASSERT(thread->error_starting);
        PAS_ASSERT(thread != filc_get_my_thread());
    }
    PAS_ASSERT(!thread->allocation_roots.size);
    PAS_ASSERT(!filc_mark_stack_num_objects(&thread->mark_stack));
    filc_raw_ptr_array_destruct(&thread->allocation_roots);
    filc_object_array_destruct(&thread->thread_locals);
#if FILC_HAS_FIBER_CONTEXT
    filc_raw_ptr_array_destruct(&thread->grey_fibers);
#endif /* FILC_HAS_FIBER_CONTEXT */
    filc_thread_destroy_space_with_guard_page(thread);
}

void filc_thread_destruct(filc_thread* thread)
{
    static const bool verbose = false;

    if (verbose)
        pas_log("destructing thread %p\n", thread);
    
    if (thread->is_fiber_exec) {
        /* The last context that ran under this execution is gone. If the fiber was abandoned while
           suspended, then its roots were in the context and not here. */
        bmalloc_deallocate(thread->cc_outline_buffer);
        bmalloc_deallocate(thread->cc_outline_aux_buffer);
        filc_raw_ptr_array_destruct(&thread->allocation_roots);
        filc_object_array_destruct(&thread->thread_locals);
#if FILC_HAS_FIBER_CONTEXT
        filc_raw_ptr_array_destruct(&thread->grey_fibers);
#endif /* FILC_HAS_FIBER_CONTEXT */
    } else
        PAS_ASSERT(thread->has_stopped || thread->error_starting || thread->forked);

    filc_mark_stack_destruct(&thread->mark_stack);

#if PAS_OS(LINUX)
    /* On Linux, pthread_condition_destroy waits if there's anyone waiting on the condition
       variable, which is totally not what we want.
       
       Also, the Linux mutex/condition destroy functions don't actually release any resources.
       
       So we can skip them. */
#else /* PAS_OS(LINUX) -> so !PAS_OS(LINUX) */
    /* Shockingly, the BSDs use a pthread_mutex/pthread_cond implementation that actually requires
       destruction. What the fugc. */
    pas_system_mutex_destruct(&thread->lock);
    pas_system_condition_destruct(&thread->cond);
#endif /* PAS_OS(LINUX) -> so end of !PAS_OS(LINUX) */

    if (verbose)
        pas_log("destructed thread %p\n", thread);
}

void filc_thread_dispose(filc_thread* thread)
{
    filc_thread_list_lock_lock();
    PAS_ASSERT(!thread->tid);
    if (thread->prev_thread)
        thread->prev_thread->next_thread = thread->next_thread;
    else {
        PAS_ASSERT(filc_first_thread == thread);
        filc_first_thread = thread->next_thread;
    }
    if (thread->next_thread)
        thread->next_thread->prev_thread = thread->prev_thread;
    thread->next_thread = NULL;
    thread->prev_thread = NULL;
    filc_thread_list_lock_unlock();
}

static void check_zthread(filc_ptr ptr)
{
    filc_check_access_special(ptr, FILC_SPECIAL_TYPE_THREAD);
}

filc_signal_handler* filc_signal_table[FILC_MAX_USER_SIGNUM + 1];

static bool user_environment_is_set = false;
static int user_argc;
static filc_ptr user_argv;
static filc_ptr user_environ;
static filc_ptr user_auxv;

static bool is_initialized = false; /* Useful for assertions. */

bool filc_exit_on_panic = false;
bool filc_quiet_panic = false;
bool filc_dump_errnos = false;
bool filc_dump_exceptions = false;
bool filc_dump_dlopens = false;
bool filc_run_global_ctors = true;
bool filc_run_global_dtors = true;
bool filc_verbose_stop_the_world = false;
unsigned filc_dump_heap_on_signal = 0;
unsigned filc_dump_stacks_on_signal = 0;

static const size_t stack_slack = 32768;

static filc_stack_limit create_null_stack_limit(void)
{
    filc_stack_limit result;
    result.stack_limit = NULL;
    result.stack_top = NULL;
    return result;
}

static filc_stack_limit compute_stack_limit_for_stack_and_size(char* stack,
                                                               size_t stack_size)
{
    static const size_t stack_slack = 32768;

    PAS_ASSERT(stack);
    PAS_ASSERT(stack_size > stack_slack);

    filc_stack_limit result;
    
    result.stack_limit = stack + stack_slack;
    result.stack_top = stack + stack_size;
    
    return result;
}

filc_stack_limit filc_try_compute_stack_limit(void)
{
    static const bool verbose = false;
    
    pthread_attr_t attr;

    if (pthread_getattr_np(pthread_self(), &attr))
        return create_null_stack_limit();
    
    char* stack;
    size_t stack_size;
    if (pthread_attr_getstack(&attr, (void**)&stack, &stack_size))
        return create_null_stack_limit();

    if (verbose)
        pas_log("stack = %p, stack_size = %zu\n", stack, stack_size);

    PAS_ASSERT(stack);
    PAS_ASSERT(stack_size);

    PAS_ASSERT(stack);
    PAS_ASSERT((char*)&stack > stack);
    PAS_ASSERT((char*)&stack < stack + stack_size);
    PAS_ASSERT((char*)&stack > stack + stack_slack);

    return compute_stack_limit_for_stack_and_size(stack, stack_size);
}

filc_stack_limit filc_compute_stack_limit(void)
{
    filc_stack_limit result = filc_try_compute_stack_limit();
    PAS_ASSERT(filc_stack_limit_did_succeed(result));
    return result;
}

static void set_stack_limit(filc_thread* thread, filc_stack_limit stack_limit)
{
    thread->stack_limit = stack_limit.stack_limit;
    thread->stack_top = stack_limit.stack_top;
    thread->original_stack_limit = stack_limit;
}

static void compute_and_set_stack_limit(filc_thread* thread)
{
    set_stack_limit(thread, filc_compute_stack_limit());
}

static int file_log_fd = -1;

static void open_new_log_file(void)
{
    char buf[100];
    snprintf(buf, sizeof(buf), "filc-log-%d.txt", getpid());
    file_log_fd = open(buf, O_CREAT | O_WRONLY, 0644);
    PAS_ASSERT(file_log_fd >= 0);
    pas_fd_stream* stream = (pas_fd_stream*)bmalloc_allocate(sizeof(pas_fd_stream));
    pas_fd_stream_construct(stream, file_log_fd);
    pas_log_stream = &stream->base;
}

static void open_new_log_file_if_necessary(void)
{
    if (file_log_fd >= 0)
        open_new_log_file();
}

#ifdef __x86_64__
static void add_cpu_indicator_globals(void);
#endif

static bool is_unsafe_signal_for_kill(int signum)
{
    unsigned index;
    for (index = num_libc_internal_signals; index--;) {
        if (signum == libc_internal_signals[index])
            return true;
    }
    return false;
}

static bool is_unsafe_signal_for_handlers(int signum)
{
    switch (signum) {
    case SIGILL:
    case SIGTRAP:
    case SIGBUS:
    case SIGSEGV:
    case SIGFPE:
        return true;
    default:
        return is_unsafe_signal_for_kill(signum);
    }
}

static void signal_pizlonator(int signum, siginfo_t* info, void* context);

static filc_signal_handler* install_dummy_signal_handler(int signum)
{
    if (filc_signal_table[signum])
        return filc_signal_table[signum];
    /* This code assumes that it's running before the GC can run. */
    PAS_ASSERT(!is_unsafe_signal_for_handlers(signum));
    filc_signal_handler* handler = (filc_signal_handler*)filc_object_special_payload_with_manual_tracking(
        filc_allocate_special_early(
            sizeof(filc_signal_handler), 1, FILC_SPECIAL_TYPE_SIGNAL_HANDLER));
    handler->function_ptr = filc_ptr_forge_null();
    PAS_ASSERT(!sigemptyset(&handler->mask));
    handler->user_signum = signum;
    handler->flags = 0;
    handler->dump_heap = false;
    handler->dump_stacks = false;
    filc_signal_table[signum] = handler;
    struct sigaction act;
    pas_zero_memory(&act, sizeof(act));
    PAS_ASSERT(!sigemptyset(&act.sa_mask));
    act.sa_flags = SA_SIGINFO;
    act.sa_sigaction = signal_pizlonator;
    if (sigaction(signum, &act, NULL) < 0)
        pas_panic("cannot install signal handler for heap dump: %s\n", strerror(errno));
    return handler;
}

/* Allocation-site profiler.
 *
 * The FilPizlonator's -filc-log-allocations option emits a filc_log_allocate call before every
 * GC-heap allocation it lowers (zgc_alloc/malloc rewrites and alloca lowerings alike), passing the
 * allocation site's origin (file:line:col plus the inline stack). Logging one line per allocation
 * is useless at scale, so this profiler aggregates instead: when FILC_ALLOC_STATS=1 is set in the
 * environment, each filc_log_allocate call bumps a count/bytes pair in a pas_hashtable keyed by
 * the origin's address (origin globals are uniqued by the compiler, so the pointer is a stable
 * key), and the exit path (at_exit_hook, called by both zsys exit natives) dumps the table sorted
 * by allocation count. This requires no changes to the target program beyond compiling it with
 * -mllvm -filc-log-allocations. */
typedef struct {
    const filc_origin* origin;
    uint64_t count;
    uint64_t bytes;
} alloc_stat_entry;

typedef const filc_origin* alloc_stat_key;

static inline alloc_stat_entry alloc_stat_entry_create_empty(void)
{
    alloc_stat_entry result;
    result.origin = (const filc_origin*)1;
    result.count = 0;
    result.bytes = 0;
    return result;
}

static inline alloc_stat_entry alloc_stat_entry_create_deleted(void)
{
    alloc_stat_entry result;
    result.origin = (const filc_origin*)2;
    result.count = 0;
    result.bytes = 0;
    return result;
}

static inline bool alloc_stat_entry_is_empty_or_deleted(alloc_stat_entry entry)
{
    return entry.origin == (const filc_origin*)1
        || entry.origin == (const filc_origin*)2;
}

static inline bool alloc_stat_entry_is_empty(alloc_stat_entry entry)
{
    return entry.origin == (const filc_origin*)1;
}

static inline bool alloc_stat_entry_is_deleted(alloc_stat_entry entry)
{
    return entry.origin == (const filc_origin*)2;
}

static inline alloc_stat_key alloc_stat_entry_get_key(alloc_stat_entry entry)
{
    return entry.origin;
}

static inline unsigned alloc_stat_key_get_hash(alloc_stat_key key)
{
    return pas_hash_ptr(key);
}

static inline bool alloc_stat_key_is_equal(alloc_stat_key a, alloc_stat_key b)
{
    return a == b;
}

PAS_CREATE_HASHTABLE(alloc_stat_table,
                     alloc_stat_entry,
                     alloc_stat_key);

static alloc_stat_table alloc_stat_table_instance;
static pas_lock alloc_stat_lock = PAS_LOCK_INITIALIZER;
static bool alloc_stats_enabled;
static bool log_allocations_verbose;
static bool alloc_stat_dumped;
static uint64_t alloc_stat_total_count;
static uint64_t alloc_stat_total_bytes;

static void alloc_stat_dump(void)
{
    if (!alloc_stats_enabled)
        return;
    pas_lock_lock(&alloc_stat_lock);
    /* Both zsys exit natives call at_exit_hook, and exit_soft can run before more exit_soft/
       exit_hard calls (exit() handlers may exit again), so make the dump one-shot. */
    if (alloc_stat_dumped) {
        pas_lock_unlock(&alloc_stat_lock);
        return;
    }
    alloc_stat_dumped = true;
    pas_log("=== Fil-C allocation stats (sites by allocation count; from -filc-log-allocations) ===\n");
    pas_log("total: %llu allocations, %llu bytes\n",
            (unsigned long long)alloc_stat_total_count,
            (unsigned long long)alloc_stat_total_bytes);
    /* Copy the occupied entries into a flat array and insertion-sort by count, descending. The
       table is bounded by the number of allocation sites, so a quadratic sort would be fine, but
       insertion sort on mostly-sorted short prefixes is cheaper in practice. */
    unsigned num_entries = alloc_stat_table_instance.key_count;
    alloc_stat_entry* entries = NULL;
    if (num_entries) {
        size_t entries_size;
        PAS_ASSERT(!pas_mul_uintptr_overflow(
                       sizeof(alloc_stat_entry), num_entries, &entries_size));
        entries = (alloc_stat_entry*)bmalloc_allocate(entries_size);
        unsigned out = 0;
        for (unsigned index = alloc_stat_table_instance.table_size; index--;) {
            alloc_stat_entry entry = alloc_stat_table_instance.table[index];
            if (alloc_stat_entry_is_empty_or_deleted(entry))
                continue;
            PAS_ASSERT(out < num_entries);
            entries[out++] = entry;
        }
        /* Insertion sort by count descending, then by bytes descending. */
        for (unsigned index = 1; index < num_entries; ++index) {
            alloc_stat_entry entry = entries[index];
            unsigned position = index;
            while (position
                   && (entries[position - 1].count < entry.count
                       || (entries[position - 1].count == entry.count
                           && entries[position - 1].bytes < entry.bytes))) {
                entries[position] = entries[position - 1];
                position--;
            }
            entries[position] = entry;
        }
        pas_log("%12s %14s  site\n", "count", "bytes");
        for (unsigned index = 0; index < num_entries; ++index) {
            pas_log("%12llu %14llu  ",
                    (unsigned long long)entries[index].count,
                    (unsigned long long)entries[index].bytes);
            filc_origin_dump_all_inline(entries[index].origin, " <- ", pas_log_stream);
            pas_log("\n");
        }
        bmalloc_deallocate(entries);
    }
    pas_log("=== end Fil-C allocation stats ===\n");
    pas_lock_unlock(&alloc_stat_lock);
}

/* Called on the exit path (both the soft and the hard one) so that the profilers report exactly
   once per process regardless of how the program exits. exit_soft runs this before exit(3), and
   exit_hard before _Exit(2); the latter used to skip the allocation dump entirely, since atexit
   handlers do not run on _Exit. The sampling profiler report is first, preserving the order that
   exit_soft/exit_hard always used. */

static void at_exit_hook(void)
{
    filc_sampling_profiler_report();
    alloc_stat_dump();
}

static filc_thread* filc_main_thread;

void filc_initialize(filc_stack_limit stack_limit)
{
    bool should_log_to_file = false;
    filc_get_bool_env("FILC_LOG_TO_FILE", &should_log_to_file);
    if (should_log_to_file)
        open_new_log_file();
    
    PAS_ASSERT(!is_initialized);

    /* There's a bunch of alignment math that is simpler if these things are true. If you make any of
       these conditions fail to hold, then it's an audit-the-runtime kind of situation. */
    PAS_ASSERT(sizeof(filc_object) == FILC_MINALIGN);
    PAS_ASSERT(FILC_MINALIGN == VERSE_HEAP_MIN_ALIGN);
    PAS_ASSERT(sizeof(filc_lower_or_box) == sizeof(void*));
    PAS_ASSERT(sizeof(filc_lower_or_box) == sizeof(uintptr_t));
    PAS_ASSERT(sizeof(filc_lower_or_box) == FILC_WORD_SIZE);

    /* The compiler hardcodes these constants. */
    PAS_ASSERT(FILC_FLIGHT_PTR_ALIGNMENT == 16);
    PAS_ASSERT(FILC_OBJECT_AUX_PTR_MASK == 0xfffffffffffflu);
    PAS_ASSERT(FILC_OBJECT_AUX_FLAGS_SHIFT == 48);
    PAS_ASSERT(sizeof(filc_object) == 16);
    PAS_ASSERT(FILC_SPECIAL_TYPE_FUNCTION == 1);
    PAS_ASSERT(FILC_SPECIAL_TYPE_MASK == 15);
    PAS_ASSERT(FILC_OBJECT_FLAG_GLOBAL == 1);
    PAS_ASSERT(FILC_OBJECT_FLAG_READONLY == 2);
    PAS_ASSERT(FILC_OBJECT_FLAG_FREE == 4);
    PAS_ASSERT(FILC_OBJECT_FLAG_GLOBAL_AUX == 16);
    PAS_ASSERT(FILC_OBJECT_FLAGS_SPECIAL_SHIFT == 7);
    PAS_ASSERT(FILC_OBJECT_FLAGS_ALIGN_SHIFT == 11);
    PAS_ASSERT(FILC_ATOMIC_BOX_BIT == 1);
    PAS_ASSERT(FILC_NUM_UNWIND_REGISTERS == 2);
    PAS_ASSERT(FILC_CC_INLINE_SIZE == 256);
    PAS_ASSERT(FILC_CC_ALIGNMENT == 64);
    PAS_ASSERT(FILC_THREAD_ALLOCATOR_OFFSET == 3072);
    if (PAS_SYSTEM_PAGE_SIZE == 4096)
        PAS_ASSERT(FILC_THREAD_ALLOCATOR_SIZE == 208);
    else {
        PAS_ASSERT(PAS_SYSTEM_PAGE_SIZE == 65536);
        PAS_ASSERT(FILC_THREAD_ALLOCATOR_SIZE == 568);
    }
    PAS_ASSERT(FILC_THREAD_MAX_INLINE_SIZE_CLASS == 416);
    PAS_ASSERT(FILC_MAX_BYTES_BETWEEN_POLLCHECKS == 10000);

#define INITIALIZE_LOCK(name) \
    pas_system_mutex_construct(&filc_## name ## _lock)
    FILC_FOR_EACH_LOCK(INITIALIZE_LOCK);
#undef INITIALIZE_LOCK

    pas_system_condition_construct(&filc_handshake_cond);

    fugc_initialize_settings();

    filc_get_bool_env("FILC_EXIT_ON_PANIC", &filc_exit_on_panic);
    filc_get_bool_env("FILC_QUIET_PANIC", &filc_quiet_panic);
    filc_get_bool_env("FILC_DUMP_ERRNOS", &filc_dump_errnos);
    filc_get_bool_env("FILC_DUMP_EXCEPTIONS", &filc_dump_exceptions);
    filc_get_bool_env("FILC_DUMP_DLOPENS", &filc_dump_dlopens);
    if (PAS_ENABLE_TESTING) {
        filc_get_bool_env("FILC_RUN_GLOBAL_CTORS", &filc_run_global_ctors);
        filc_get_bool_env("FILC_RUN_GLOBAL_DTORS", &filc_run_global_dtors);
    }
    filc_get_bool_env("FILC_VERBOSE_STW", &filc_verbose_stop_the_world);
    filc_get_unsigned_env("FILC_DUMP_HEAP_ON_SIGNAL", &filc_dump_heap_on_signal);
    filc_get_unsigned_env("FILC_DUMP_STACKS_ON_SIGNAL", &filc_dump_stacks_on_signal);

    filc_get_bool_env("FILC_ALLOC_STATS", &alloc_stats_enabled);
    filc_get_bool_env("FILC_LOG_ALLOCATIONS", &log_allocations_verbose);
    if (alloc_stats_enabled)
        alloc_stat_table_construct(&alloc_stat_table_instance);

    filc_override_settings_if_appropriate();
    
    fugc_parse_settings();
    filc_sampling_profiler_parse_settings();

    bool should_dump_setup = false;
    filc_get_bool_env("FILC_DUMP_SETUP", &should_dump_setup);
    if (should_dump_setup) {
        pas_log("filc setup:\n");
        pas_log("    version: 0.688\n");
        pas_log("    page size: %zu (OS), %zu (simulated), %zu (build)\n",
                pas_real_page_size(), pas_page_malloc_alignment(), PAS_SYSTEM_PAGE_SIZE);
        pas_log("    testing library: %s\n", PAS_ENABLE_TESTING ? "yes" : "no");
        pas_log("    exit on panic: %s\n", filc_exit_on_panic ? "yes" : "no");
        pas_log("    dump errnos: %s\n", filc_dump_errnos ? "yes" : "no");
        pas_log("    run global ctors: %s\n", filc_run_global_ctors ? "yes" : "no");
        pas_log("    run global dtors: %s\n", filc_run_global_dtors ? "yes" : "no");
        pas_log("    verbose stop the world: %s\n", filc_verbose_stop_the_world ? "yes" : "no");
        pas_log("    dump heap on signal: ");
        if (filc_dump_heap_on_signal)
            pas_log("yes, signal %u\n", filc_dump_heap_on_signal);
        else
            pas_log("no\n");
        pas_log("    dump stacks on signal: ");
        if (filc_dump_heap_on_signal)
            pas_log("yes, signal %u\n", filc_dump_stacks_on_signal);
        else
            pas_log("no\n");
        fugc_dump_setup();
        filc_sampling_profiler_dump_settings();
    }
    
    fugc_initialize_heaps();

    filc_object_array_construct(&filc_global_variable_roots);
#ifdef __x86_64__
    add_cpu_indicator_globals();
#endif
    
    filc_object_array_construct(&filc_global_variable_root_ptrs);

    filc_thread* thread = filc_thread_create_with_manual_tracking(NULL);
    thread->has_started = true;
    thread->has_stopped = false;
    thread->thread = pthread_self();
    thread->tid = gettid();
    filc_main_thread = thread;
    pas_fence();
    thread->has_initialized = true;
    thread->tlc_node = verse_heap_get_thread_local_cache_node();
    thread->tlc_node_version = pas_thread_local_cache_node_version(thread->tlc_node);
    PAS_ASSERT(!pthread_key_create(&filc_thread_key, NULL));
    PAS_ASSERT(!pthread_setspecific(filc_thread_key, thread));
    PAS_ASSERT(filc_stack_limit_did_succeed(stack_limit));
    set_stack_limit(thread, stack_limit);

    /* This code assumes that it's running before the GC can run. */
    if (filc_dump_heap_on_signal)
        install_dummy_signal_handler(filc_dump_heap_on_signal)->dump_heap = true;
    if (filc_dump_stacks_on_signal)
        install_dummy_signal_handler(filc_dump_stacks_on_signal)->dump_stacks = true;

    /* This has to happen *after* we do our primordial allocations. */
    fugc_initialize_collector();
    filc_sampling_profiler_initialize();

    is_initialized = true;
}

PAS_NEVER_INLINE pas_allocation_result filc_thread_allocate_slow(size_t size)
{
    return verse_heap_allocate(fugc_default_heap, size);
}

filc_thread* filc_get_my_thread(void)
{
    return (filc_thread*)pthread_getspecific(filc_thread_key);
}

void filc_assert_my_thread_is_entered(void)
{
    filc_thread* my_thread = filc_get_my_thread();
    PAS_ASSERT(my_thread);
    PAS_ASSERT(filc_thread_is_entered(my_thread));
}

void filc_assert_my_thread_is_not_entered(void)
{
    filc_thread* my_thread = filc_get_my_thread();
    PAS_ASSERT(!my_thread || !filc_thread_is_entered(my_thread));
}

void filc_snapshot_threads(filc_thread*** threads, size_t* num_threads)
{
    filc_thread_list_lock_lock();
    *num_threads = 0;
    filc_thread* thread;
    for (thread = filc_first_thread; thread; thread = thread->next_thread) {
        if (thread == filc_first_thread)
            PAS_ASSERT(!thread->prev_thread);
        else
            PAS_ASSERT(thread->prev_thread->next_thread == thread);
        if (thread->next_thread)
            PAS_ASSERT(thread->next_thread->prev_thread == thread);
        (*num_threads)++;
    }
    if (threads) {
        /* NOTE: This barely works with fork! We snapshot exited, which disagrees with the idea that
           we can only bmalloc_allocate when entered. But, we snapshot when handshaking, and we cannot
           have handshakes in progress at time of fork, so it's fine. */
        *threads = (filc_thread**)bmalloc_allocate(sizeof(filc_thread*) * *num_threads);
        size_t index = 0;
        for (thread = filc_first_thread; thread; thread = thread->next_thread)
            (*threads)[index++] = thread;
    }
    filc_thread_list_lock_unlock();
}

size_t filc_count_threads(void)
{
    size_t result;
    filc_snapshot_threads(NULL, &result);
    return result;
}

bool filc_thread_participates_in_handshakes(filc_thread* thread)
{
    if (thread->is_fiber_exec)
        thread = thread->carrier;
    return thread->has_started;
}

bool filc_thread_participates_in_pollchecks(filc_thread* thread)
{
    if (thread->is_fiber_exec)
        thread = thread->carrier;
    return filc_thread_participates_in_handshakes(thread) && !thread->is_stopping;
}

void filc_thread_assert_participates_in_handshakes(filc_thread* thread)
{
    PAS_ASSERT(thread->has_started);
}

void filc_thread_assert_participates_in_pollchecks(filc_thread* thread)
{
    filc_thread_assert_participates_in_handshakes(thread);
    PAS_ASSERT(!thread->is_stopping);
}

void filc_stop_the_world(void)
{
    static const bool verbose = false;
    
    filc_assert_my_thread_is_not_entered();
    filc_handshake_lock_lock();
    if (filc_stop_the_world_count++) {
        filc_handshake_lock_unlock();
        return;
    }
    
    sigset_t fullset;
    sigset_t oldset;
    pas_reasonably_fill_sigset(&fullset);
    if (verbose)
        pas_log("%s: blocking signals\n", __PRETTY_FUNCTION__);
    PAS_ASSERT(!pthread_sigmask(SIG_BLOCK, &fullset, &oldset));
    
    filc_thread** threads;
    size_t num_threads;
    filc_snapshot_threads(&threads, &num_threads);

    size_t index;
    for (index = num_threads; index--;) {
        filc_thread* thread = threads[index];
        if (!filc_thread_participates_in_handshakes(thread))
            continue;

        pas_system_mutex_lock(&thread->lock);
        for (;;) {
            uint8_t old_state = thread->exec->state;
            PAS_ASSERT(!(old_state & FILC_THREAD_STATE_STOP_REQUESTED));
            uint8_t new_state = old_state | FILC_THREAD_STATE_STOP_REQUESTED;
            if (pas_compare_and_swap_uint8_weak(&thread->exec->state, old_state, new_state))
                break;
        }
        pas_system_mutex_unlock(&thread->lock);
    }

    for (index = num_threads; index--;) {
        filc_thread* thread = threads[index];
        if (!filc_thread_participates_in_handshakes(thread))
            continue;

        pas_system_mutex_lock(&thread->lock);
        while ((thread->exec->state & FILC_THREAD_STATE_ENTERED))
            pas_system_condition_wait(&thread->cond, &thread->lock);
        pas_system_mutex_unlock(&thread->lock);
    }

    bmalloc_deallocate(threads);

    if (verbose)
        pas_log("%s: unblocking signals\n", __PRETTY_FUNCTION__);
    PAS_ASSERT(!pthread_sigmask(SIG_SETMASK, &oldset, NULL));

    filc_handshake_lock_unlock();
}

void filc_resume_the_world(void)
{
    static const bool verbose = false;
    
    filc_assert_my_thread_is_not_entered();
    filc_handshake_lock_lock();
    if (--filc_stop_the_world_count) {
        filc_handshake_lock_unlock();
        return;
    }

    sigset_t fullset;
    sigset_t oldset;
    pas_reasonably_fill_sigset(&fullset);
    if (verbose)
        pas_log("%s: blocking signals\n", __PRETTY_FUNCTION__);
    PAS_ASSERT(!pthread_sigmask(SIG_BLOCK, &fullset, &oldset));
    
    filc_thread** threads;
    size_t num_threads;
    filc_snapshot_threads(&threads, &num_threads);

    size_t index;
    for (index = num_threads; index--;) {
        filc_thread* thread = threads[index];
        if (!filc_thread_participates_in_handshakes(thread))
            continue;

        pas_system_mutex_lock(&thread->lock);
        for (;;) {
            uint8_t old_state = thread->exec->state;
            PAS_ASSERT(old_state & FILC_THREAD_STATE_STOP_REQUESTED);
            uint8_t new_state = old_state & ~FILC_THREAD_STATE_STOP_REQUESTED;
            if (pas_compare_and_swap_uint8_weak(&thread->exec->state, old_state, new_state))
                break;
        }
        pas_system_condition_broadcast(&thread->cond);
        pas_system_mutex_unlock(&thread->lock);
    }

    bmalloc_deallocate(threads);
    if (verbose)
        pas_log("%s: unblocking signals\n", __PRETTY_FUNCTION__);
    PAS_ASSERT(!pthread_sigmask(SIG_SETMASK, &oldset, NULL));
    pas_system_condition_broadcast(&filc_handshake_cond);
    filc_handshake_lock_unlock();
}

void filc_wait_for_world_resumption_holding_lock(void)
{
    filc_handshake_lock_assert_held();
    while (filc_stop_the_world_count)
        pas_system_condition_wait(&filc_handshake_cond, &filc_handshake_lock);
}

static void run_pollcheck_callback(filc_thread* thread)
{
    /* Worth noting that this may run either with the thread having entered, or with the thread
       having exited. It doesn't matter.
    
       What matters is that we're holding the lock! */
    PAS_ASSERT(thread->exec->state & FILC_THREAD_STATE_CHECK_REQUESTED);
    PAS_ASSERT(thread->pollcheck_callback);
    filc_thread_assert_participates_in_handshakes(thread);
    if (filc_thread_participates_in_pollchecks(thread))
        thread->pollcheck_callback(thread, thread->pollcheck_arg);
    thread->pollcheck_callback = NULL;
    thread->pollcheck_arg = NULL;
    for (;;) {
        uint8_t old_state = thread->exec->state;
        PAS_ASSERT(old_state & FILC_THREAD_STATE_CHECK_REQUESTED);
        uint8_t new_state = old_state & ~FILC_THREAD_STATE_CHECK_REQUESTED;
        if (pas_compare_and_swap_uint8_weak(&thread->exec->state, old_state, new_state))
            break;
    }
    PAS_ASSERT(!(thread->exec->state & FILC_THREAD_STATE_CHECK_REQUESTED));
    PAS_ASSERT(!thread->pollcheck_callback);
    PAS_ASSERT(!thread->pollcheck_arg);
}

/* Returns true if the callback has run already (either because we ran it or because it ran already
   some other way.

   The thread's lock must be held to call this! */
static bool run_pollcheck_callback_from_handshake(filc_thread* thread)
{
    if (!(thread->exec->state & FILC_THREAD_STATE_CHECK_REQUESTED)) {
        PAS_ASSERT(!thread->pollcheck_callback);
        PAS_ASSERT(!thread->pollcheck_arg);
        return true;
    }

    PAS_ASSERT(thread->pollcheck_callback);
    
    if (!(thread->exec->state & FILC_THREAD_STATE_ENTERED)) {
        run_pollcheck_callback(thread);
        return true;
    }

    return false;
}

void filc_soft_handshake_no_op_callback(filc_thread* my_thread, void* arg)
{
    PAS_ASSERT(my_thread);
    PAS_ASSERT(!arg);
}

void filc_soft_handshake(void (*callback)(filc_thread* my_thread, void* arg), void* arg)
{
    static const bool verbose = false;

    filc_assert_my_thread_is_not_entered();
    filc_handshake_lock_lock();

    sigset_t fullset;
    sigset_t oldset;
    pas_reasonably_fill_sigset(&fullset);
    if (verbose)
        pas_log("%s: blocking signals\n", __PRETTY_FUNCTION__);
    PAS_ASSERT(!pthread_sigmask(SIG_BLOCK, &fullset, &oldset));

    filc_thread** threads;
    size_t num_threads;
    filc_snapshot_threads(&threads, &num_threads);

    /* Tell all the threads that the soft handshake is happening sort of as fast as we possibly
       can, so without calling the callback just yet. We want to maximize the window of time during
       which all threads know that they're supposed to do work for us.
    
       It's questionable if that buys us anything. It does create this kind of situation where
       filc_enter() has to consider the possibility of a pollcheck having been requested, which is
       perhaps awkward. */
    size_t index;
    for (index = num_threads; index--;) {
        filc_thread* thread = threads[index];
        if (!filc_thread_participates_in_handshakes(thread))
            continue;

        pas_system_mutex_lock(&thread->lock);
        PAS_ASSERT(!thread->pollcheck_callback);
        PAS_ASSERT(!thread->pollcheck_arg);
        thread->pollcheck_callback = callback;
        thread->pollcheck_arg = arg;

        for (;;) {
            uint8_t old_state = thread->exec->state;
            PAS_ASSERT(!(old_state & FILC_THREAD_STATE_CHECK_REQUESTED));
            uint8_t new_state = old_state | FILC_THREAD_STATE_CHECK_REQUESTED;
            if (pas_compare_and_swap_uint8_weak(&thread->exec->state, old_state, new_state))
                break;
        }
        pas_system_mutex_unlock(&thread->lock);
    }

    /* Try to run any callbacks we can run ourselves. In the time it takes us to do this, the threads
       that have to run the callbacks themselves might just end up doing it. */
    for (index = num_threads; index--;) {
        filc_thread* thread = threads[index];
        if (!filc_thread_participates_in_handshakes(thread))
            continue;
        
        pas_system_mutex_lock(&thread->lock);
        run_pollcheck_callback_from_handshake(thread);
        pas_system_mutex_unlock(&thread->lock);
    }

    /* Now actually wait for every thread to do it. */
    for (index = num_threads; index--;) {
        filc_thread* thread = threads[index];
        if (!filc_thread_participates_in_handshakes(thread))
            continue;
        
        pas_system_mutex_lock(&thread->lock);
        while (!run_pollcheck_callback_from_handshake(thread))
            pas_system_condition_wait(&thread->cond, &thread->lock);
        pas_system_mutex_unlock(&thread->lock);
    }
    
    bmalloc_deallocate(threads);
    if (verbose)
        pas_log("%s: unblocking signals\n", __PRETTY_FUNCTION__);
    PAS_ASSERT(!pthread_sigmask(SIG_SETMASK, &oldset, NULL));
    filc_handshake_lock_unlock();
}

void filc_runtime_threads_handshake(void (*callback)(void* arg), void* arg)
{
    /* FIXME: This is currently quite inefficient because it does things sequentially. */
    pas_scavenger_handshake(callback, arg);
    fugc_handshake(callback, arg);

    /* FIXME: We could support handshaking the profiler. */
    PAS_ASSERT(!filc_sampling_profiler_enabled);
}

static void run_pollcheck_callback_if_necessary(filc_thread* my_thread)
{
    if (my_thread->state & FILC_THREAD_STATE_CHECK_REQUESTED) {
        run_pollcheck_callback(my_thread->carrier);
        pas_system_condition_broadcast(&my_thread->carrier->cond);
    }
}

void filc_enter(filc_thread* my_thread)
{
    static const bool verbose = false;
    
    /* There's some future world where maybe we turn these into testing asserts. But for now, we only
       enter/exit for syscalls, so it probably doesn't matter and it's probably worth it to do a ton
       of assertions. */
    PAS_ASSERT(my_thread == filc_get_my_thread());
    PAS_ASSERT(!(my_thread->state & FILC_THREAD_STATE_DEFERRED_SIGNAL));
    PAS_ASSERT(!(my_thread->state & FILC_THREAD_STATE_ENTERED));
    
    for (;;) {
        uint8_t old_state = my_thread->state;
        PAS_ASSERT(!(old_state & FILC_THREAD_STATE_DEFERRED_SIGNAL));
        PAS_ASSERT(!(old_state & FILC_THREAD_STATE_ENTERED));
        if ((old_state & (FILC_THREAD_STATE_CHECK_REQUESTED |
                          FILC_THREAD_STATE_STOP_REQUESTED))) {
            /* NOTE: We could avoid doing this if the ENTERED state used by signal handling
               was separate from the ENTERED state used for all other purposes.
            
               Note sure it's worth it, since we would only get here for STOP (super rare) or
               for CHECK requests that happen while we're exited (super rare since that's a
               transient kind of state). */
            sigset_t fullset;
            sigset_t oldset;
            pas_reasonably_fill_sigset(&fullset);
            if (verbose)
                pas_log("%s: blocking signals\n", __PRETTY_FUNCTION__);
            PAS_ASSERT(!pthread_sigmask(SIG_BLOCK, &fullset, &oldset));
            pas_system_mutex_lock(&my_thread->carrier->lock);
            PAS_ASSERT(!(my_thread->state & FILC_THREAD_STATE_DEFERRED_SIGNAL));
            PAS_ASSERT(!(my_thread->state & FILC_THREAD_STATE_ENTERED));
            run_pollcheck_callback_if_necessary(my_thread);
            if ((my_thread->state & FILC_THREAD_STATE_STOP_REQUESTED)
                && filc_verbose_stop_the_world) {
                pas_log("[%d] thread %u (%p) stopping\n", pas_getpid(), my_thread->tid, my_thread);
                filc_thread_dump_stack(my_thread, pas_log_stream);
            }
            while ((my_thread->state & FILC_THREAD_STATE_STOP_REQUESTED)) {
                PAS_ASSERT(!(my_thread->state & FILC_THREAD_STATE_ENTERED));
                pas_system_condition_wait(&my_thread->carrier->cond, &my_thread->carrier->lock);
            }
            pas_system_mutex_unlock(&my_thread->carrier->lock);
            if (verbose)
                pas_log("%s: unblocking signals\n", __PRETTY_FUNCTION__);
            PAS_ASSERT(!pthread_sigmask(SIG_SETMASK, &oldset, NULL));
            continue;
        }

        uint8_t new_state = old_state | FILC_THREAD_STATE_ENTERED;
        if (pas_compare_and_swap_uint8_weak(&my_thread->state, old_state, new_state))
            break;
    }

    PAS_ASSERT((my_thread->state & FILC_THREAD_STATE_ENTERED));
}

static uintptr_t heap_dump_count = 0;

static void call_signal_handler(filc_thread* my_thread, filc_signal_handler* handler, siginfo_t* info)
{
    static const bool verbose = false;
    
    PAS_ASSERT(handler);
    PAS_ASSERT(handler->user_signum == info->si_signo);

    if (verbose)
        pas_log("signal: %d\n", info->si_signo);

    /* It's likely that we have a top native frame and it's not locked. Lock it to prevent assertions
       in that case. */
    bool was_top_native_frame_unlocked =
        my_thread->top_native_frame && !my_thread->top_native_frame->locked;
    if (was_top_native_frame_unlocked)
        filc_lock_top_native_frame(my_thread);

    FILC_DEFINE_FRAME("call_signal_handler");
    filc_push_frame(my_thread, frame);

    filc_native_frame native_frame;
    filc_push_native_frame(my_thread, &native_frame);

    if (handler->dump_heap || handler->dump_stacks) {
        filc_increase_special_signal_deferral_depth(my_thread);
        if (handler->dump_heap) {
            filc_exit(my_thread);
            uintptr_t heap_dump_number = pas_atomic_exchange_add_uintptr(&heap_dump_count, 1);
            char filename[100];
            snprintf(filename, sizeof(filename), "heap-dump-%d-%zu.txt",
                     getpid(), (size_t)heap_dump_number);
            pas_log("[%d] dump heap to %s...\n", getpid(), filename);
            int fd = open(filename, O_CREAT | O_WRONLY | O_EXCL, 0600);
            if (fd < 0)
                pas_log("[%d] heap dump failed: %s\n", getpid(), strerror(errno));
            else {
                filc_dump_heap(fd);
                pas_log("[%d] heap dump complete.\n", getpid());
                close(fd);
            }
            filc_enter(my_thread);
        }
        if (handler->dump_stacks) {
            filc_exit(my_thread);
            filc_dump_stacks();
            filc_enter(my_thread);
        }
        filc_decrease_special_signal_deferral_depth(my_thread);
    }

    /* Load the function from the handler first since as soon as we exit, the handler might get GC'd.
       Also, we're choosing not to rely on the fact that functions are global and we track them
       anyway. */
    filc_ptr function_ptr = filc_flight_ptr_load(my_thread, &handler->function_ptr);
    if (filc_ptr_ptr(function_ptr)) {
        /* At this point, a GC can happen and we're not rooting the handler. So, we cannot touch the
           handler anymore after this point. */
        
        filc_ptr info_ptr = filc_ptr_create_with_object(
            my_thread,
            filc_allocate_with_alignment(my_thread, sizeof(siginfo_t), alignof(siginfo_t)));
        memcpy(filc_ptr_ptr(info_ptr), info, sizeof(siginfo_t));
        
        filc_call_user_void_int_ptr_ptr(
            my_thread, function_ptr, info->si_signo, info_ptr, filc_ptr_forge_null());
    }

    filc_pop_native_frame(my_thread, &native_frame);
    filc_pop_frame(my_thread, frame);

    if (was_top_native_frame_unlocked)
        filc_unlock_top_native_frame(my_thread);
}

static void lookup_and_call_signal_handler_with_mask(filc_thread* my_thread, siginfo_t* info)
{
    static const bool verbose = false;
    PAS_ASSERT(info->si_signo);
    PAS_ASSERT((unsigned)info->si_signo <= FILC_MAX_USER_SIGNUM);
    filc_signal_handler* handler = filc_signal_table[info->si_signo];
    PAS_ASSERT(handler);
    sigset_t oldset;
    if (verbose)
        pas_log("%s: blocking signals\n", __PRETTY_FUNCTION__);
    PAS_ASSERT(!pthread_sigmask(SIG_BLOCK, &handler->mask, &oldset));
    call_signal_handler(my_thread, handler, info);
    if (verbose)
        pas_log("%s: unblocking signals\n", __PRETTY_FUNCTION__);
    PAS_ASSERT(!pthread_sigmask(SIG_SETMASK, &oldset, NULL));
}

static void handle_deferred_signals(filc_thread* my_thread)
{
    static const bool verbose = false;
    
    PAS_ASSERT(my_thread == filc_get_my_thread());
    PAS_ASSERT(my_thread->state & FILC_THREAD_STATE_ENTERED);
    PAS_ASSERT(!my_thread->special_signal_deferral_depth);

    for (;;) {
        uint8_t old_state = my_thread->state;
        if (!(old_state & FILC_THREAD_STATE_DEFERRED_SIGNAL))
            return;
        uint8_t new_state = old_state & ~FILC_THREAD_STATE_DEFERRED_SIGNAL;
        if (pas_compare_and_swap_uint8_weak(&my_thread->state, old_state, new_state))
            break;
    }

    filc_consume_deferred_signals(my_thread);
}

static void broadcast_if_thread_stopped(filc_thread* my_thread)
{
    static const bool verbose = false;
    
    if ((my_thread->state & FILC_THREAD_STATE_STOP_REQUESTED)) {
        sigset_t fullset;
        sigset_t oldset;
        pas_reasonably_fill_sigset(&fullset);
        if (verbose)
            pas_log("%s: blocking signals\n", __PRETTY_FUNCTION__);
        PAS_ASSERT(!pthread_sigmask(SIG_BLOCK, &fullset, &oldset));
        pas_system_mutex_lock(&my_thread->carrier->lock);
        pas_system_condition_broadcast(&my_thread->carrier->cond);
        pas_system_mutex_unlock(&my_thread->carrier->lock);
        if (verbose)
            pas_log("%s: unblocking signals\n", __PRETTY_FUNCTION__);
        PAS_ASSERT(!pthread_sigmask(SIG_SETMASK, &oldset, NULL));
    }
}

void filc_exit(filc_thread* my_thread)
{
    static const bool verbose = false;
    
    PAS_ASSERT(my_thread == filc_get_my_thread());
    PAS_ASSERT(my_thread->state & FILC_THREAD_STATE_ENTERED);
    
    for (;;) {
        uint8_t old_state = my_thread->state;
        PAS_ASSERT(old_state & FILC_THREAD_STATE_ENTERED);

        if (old_state & FILC_THREAD_STATE_DEFERRED_SIGNAL) {
            handle_deferred_signals(my_thread);
            continue;
        }

        if ((old_state & FILC_THREAD_STATE_CHECK_REQUESTED)) {
            pas_system_mutex_lock(&my_thread->carrier->lock);
            PAS_ASSERT(my_thread->state & FILC_THREAD_STATE_ENTERED);
            run_pollcheck_callback_if_necessary(my_thread);
            pas_system_mutex_unlock(&my_thread->carrier->lock);
            continue;
        }

        PAS_ASSERT(!(old_state & FILC_THREAD_STATE_DEFERRED_SIGNAL));
        PAS_ASSERT(!(old_state & FILC_THREAD_STATE_CHECK_REQUESTED));
        uint8_t new_state = old_state & ~FILC_THREAD_STATE_ENTERED;
        if (pas_compare_and_swap_uint8_weak(&my_thread->state, old_state, new_state))
            break;
    }

    PAS_ASSERT(!(my_thread->state & FILC_THREAD_STATE_DEFERRED_SIGNAL));
    PAS_ASSERT(!(my_thread->state & FILC_THREAD_STATE_ENTERED));

    broadcast_if_thread_stopped(my_thread);
}

void filc_increase_special_signal_deferral_depth(filc_thread* my_thread)
{
    PAS_ASSERT(my_thread == filc_get_my_thread());
    PAS_ASSERT(my_thread->state & FILC_THREAD_STATE_ENTERED);
    my_thread->special_signal_deferral_depth++;
    PAS_ASSERT(my_thread->special_signal_deferral_depth);
    pas_compiler_fence();
    for (;;) {
        uint8_t old_state = my_thread->state;
        PAS_ASSERT(old_state & FILC_THREAD_STATE_ENTERED);
        if (!(old_state & FILC_THREAD_STATE_DEFERRED_SIGNAL))
            break;
        uint8_t new_state = old_state & ~FILC_THREAD_STATE_DEFERRED_SIGNAL;
        if (pas_compare_and_swap_uint8_weak(&my_thread->state, old_state, new_state)) {
            my_thread->carrier->have_deferred_signal_special = true;
            break;
        }
    }
}

static void handle_special_signal_deferral_depth_decrease(filc_thread* my_thread)
{
    pas_compiler_fence();
    if (!my_thread->special_signal_deferral_depth && my_thread->carrier->have_deferred_signal_special) {
        my_thread->carrier->have_deferred_signal_special = false;
        for (;;) {
            uint8_t old_state = my_thread->state;
            PAS_ASSERT(old_state & FILC_THREAD_STATE_ENTERED);
            /* NOTE: Since we've decreased the deferral depth at this point, the DEFERRED_SIGNAL
               bit might be set already. So we cannot assert that it isn't. */
            uint8_t new_state = old_state | FILC_THREAD_STATE_DEFERRED_SIGNAL;
            if (pas_compare_and_swap_uint8_weak(&my_thread->state, old_state, new_state))
                break;
        }
    }
}

void filc_decrease_special_signal_deferral_depth(filc_thread* my_thread)
{
    PAS_ASSERT(my_thread == filc_get_my_thread());
    PAS_ASSERT(my_thread->state & FILC_THREAD_STATE_ENTERED);
    PAS_ASSERT(!(my_thread->state & FILC_THREAD_STATE_DEFERRED_SIGNAL));
    PAS_ASSERT(my_thread->special_signal_deferral_depth);
    my_thread->special_signal_deferral_depth--;
    handle_special_signal_deferral_depth_decrease(my_thread);
}

void filc_defer_signal(filc_thread* my_thread, siginfo_t* info)
{
    static const bool verbose = false;

    PAS_ASSERT(info);
    PAS_ASSERT(info->si_signo);

    my_thread = my_thread->carrier;
    
    sigset_t fullset;
    sigset_t oldset;
    pas_reasonably_fill_sigset(&fullset);
    if (verbose)
        pas_log("%s: blocking signals\n", __PRETTY_FUNCTION__);
    PAS_ASSERT(!pthread_sigmask(SIG_BLOCK, &fullset, &oldset));

    size_t index = my_thread->num_deferred_signals++;

    if (index < FILC_INLINE_SIGNAL_QUEUE_SIZE)
        my_thread->inline_signal_queue[index] = *info;
    else {
        index -= FILC_INLINE_SIGNAL_QUEUE_SIZE;
        index %= FILC_SIGNAL_QUEUE_CHUNK_SIZE;
        
        filc_signal_queue_chunk* chunk;
        if (!index) {
            pas_aligned_allocation_result allocation_result =
                pas_page_malloc_try_allocate_without_deallocating_padding(
                    pas_round_up_to_power_of_2(
                        sizeof(filc_signal_queue_chunk),
                        pas_page_malloc_alignment()),
                    pas_alignment_create_trivial(),
                    pas_committed);
            PAS_ASSERT(allocation_result.result);
            chunk = (filc_signal_queue_chunk*)allocation_result.result;
            if (my_thread->first_signal_queue_chunk) {
                PAS_ASSERT(my_thread->last_signal_queue_chunk);
                my_thread->last_signal_queue_chunk->header.next = chunk;
            } else {
                PAS_ASSERT(!my_thread->last_signal_queue_chunk);
                my_thread->first_signal_queue_chunk = chunk;
            }
            my_thread->last_signal_queue_chunk = chunk;
        } else {
            chunk = my_thread->last_signal_queue_chunk;
            PAS_ASSERT(chunk);
        }

        PAS_ASSERT(index < FILC_SIGNAL_QUEUE_CHUNK_SIZE);
        chunk->infos[index] = *info;
    }
    
    if (verbose)
        pas_log("%s: unblocking signals\n", __PRETTY_FUNCTION__);
    PAS_ASSERT(!pthread_sigmask(SIG_SETMASK, &oldset, NULL));
}

void filc_consume_deferred_signals(filc_thread* my_thread)
{
    static const bool verbose = false;

    PAS_ASSERT(filc_thread_is_entered(my_thread));

    filc_thread* carrier = my_thread->carrier;

    if (!carrier->num_deferred_signals)
        return;

    sigset_t fullset;
    sigset_t oldset;
    pas_reasonably_fill_sigset(&fullset);
    if (verbose)
        pas_log("%s: blocking signals\n", __PRETTY_FUNCTION__);
    PAS_ASSERT(!pthread_sigmask(SIG_BLOCK, &fullset, &oldset));

    size_t num_deferred_signals = carrier->num_deferred_signals;
    size_t num_inline_signals = pas_min_uintptr(FILC_INLINE_SIGNAL_QUEUE_SIZE, num_deferred_signals);
    siginfo_t* inline_signals = (siginfo_t*)bmalloc_allocate(
        filc_mul_size(sizeof(siginfo_t), num_inline_signals));
    memcpy(inline_signals, carrier->inline_signal_queue,
           filc_mul_size(sizeof(siginfo_t), num_inline_signals));
    filc_signal_queue_chunk* signal_queue_chunk = carrier->first_signal_queue_chunk;

    carrier->num_deferred_signals = 0;
    carrier->first_signal_queue_chunk = NULL;
    carrier->last_signal_queue_chunk = NULL;
    
    if (verbose)
        pas_log("%s: unblocking signals\n", __PRETTY_FUNCTION__);
    PAS_ASSERT(!pthread_sigmask(SIG_SETMASK, &oldset, NULL));

    /* This code plays an imperfect game with ordering. Since we have unblocked signals and we're
       calling into user code, it's possible for another signal to arrive and be serviced by
       pollchecks (or exits) in the user code. Those signals would arrive before the ones we're
       processing in this queue, which isn't quite right.
       
       FIXME: Eventually, make this algorithm handle the order correctly.
    
       Here's a way to do that: continue to mask signals to the end of this function while working
       with the live signal queue data structure. Unmask signals only when calling a signal handler
       (and in that case, change the mask to the signal handler's mask directly). Have a separate
       field in filc_thread that indicates our index in the queue. Have this function hold the queue
       version (which gets bumped anytime we flush the queue all the way), and anytime it returns to
       masking all signals after the signal handler, it checks if we're still on the same version of
       the queue (if not, just return). We never have to worry about our index being advanced further
       except if the queue is flushed all the way, and we can assert that.
    
       This would make it so that recursive signal delivery inside the signal handler just keeps
       flushing the queue, and either flushes it to the point of the most recently delivered signal,
       or further than that, or recurses and that recursive call flushes the queue. I believe that's
       exactly what the kernel would do. */

    size_t index;
    for (index = 0; index < num_inline_signals; ++index)
        lookup_and_call_signal_handler_with_mask(my_thread, inline_signals + index);
    bmalloc_deallocate(inline_signals);
    PAS_ASSERT(num_deferred_signals >= num_inline_signals);
    num_deferred_signals -= num_inline_signals;

    PAS_ASSERT(!!num_deferred_signals == !!signal_queue_chunk);

    while (signal_queue_chunk) {
        PAS_ASSERT(num_deferred_signals);
        PAS_ASSERT(num_inline_signals == FILC_INLINE_SIGNAL_QUEUE_SIZE);
        
        for (index = 0;
             index < pas_min_uintptr(num_deferred_signals, FILC_SIGNAL_QUEUE_CHUNK_SIZE);
             ++index)
            lookup_and_call_signal_handler_with_mask(my_thread, signal_queue_chunk->infos + index);
        
        filc_signal_queue_chunk* next = signal_queue_chunk->header.next;
        pas_page_malloc_deallocate(
            signal_queue_chunk,
            pas_round_up_to_power_of_2(
                sizeof(filc_signal_queue_chunk),
                pas_page_malloc_alignment()));
        signal_queue_chunk = next;
        if (num_deferred_signals < FILC_SIGNAL_QUEUE_CHUNK_SIZE) {
            PAS_ASSERT(!signal_queue_chunk);
            break;
        }
        num_deferred_signals -= FILC_SIGNAL_QUEUE_CHUNK_SIZE;
    }
}

size_t filc_native_znum_deferred_signals(filc_thread* my_thread)
{
    return my_thread->carrier->num_deferred_signals;
}

size_t filc_native_zgc_get_allocation_size(filc_thread* my_thread, filc_ptr ptr)
{
    PAS_UNUSED_PARAM(my_thread);
    return verse_heap_get_allocation_size_inline((uintptr_t)filc_ptr_ptr(ptr));
}

void filc_enter_with_allocation_root(filc_thread* my_thread, void* allocation_root)
{
    filc_enter(my_thread);
    filc_pop_allocation_root(my_thread, allocation_root);
}

void filc_exit_with_allocation_root(filc_thread* my_thread, void* allocation_root)
{
    filc_push_allocation_root(my_thread, allocation_root);
    filc_exit(my_thread);
}

filc_raw_ptr_array* filc_raw_ptr_array_create(void)
{
    filc_raw_ptr_array* result = (filc_raw_ptr_array*)bmalloc_allocate(sizeof(filc_raw_ptr_array));
    filc_raw_ptr_array_construct(result);
    return result;
}

void filc_raw_ptr_array_destroy(filc_raw_ptr_array* array)
{
    PAS_ASSERT(array);
    filc_raw_ptr_array_destruct(array);
    bmalloc_deallocate(array);
}

void filc_raw_ptr_array_add(filc_raw_ptr_array* array, void* ptr)
{
    if (array->size >= array->capacity) {
        void** new_array;
        unsigned new_capacity;
        
        PAS_ASSERT(array->size == array->capacity);
        if (array->capacity)
            PAS_ASSERT(!pas_mul_uint32_overflow(array->capacity, 2, &new_capacity));
        else
            new_capacity = 2;

        new_array = (void**)bmalloc_allocate(sizeof(void*) * new_capacity);
        memcpy(new_array, array->array, sizeof(void*) * array->size);

        bmalloc_deallocate(array->array);
        array->array = new_array;
        array->capacity = new_capacity;
        PAS_ASSERT(array->size < array->capacity);
    }

    array->array[array->size++] = ptr;
}

void filc_ptr_array_add(filc_thread* my_thread, filc_ptr_array* array, filc_ptr ptr)
{
    if (array->size >= array->capacity) {
        filc_ptr* new_array;
        unsigned new_capacity;
        
        PAS_ASSERT(array->size == array->capacity);
        if (array->capacity)
            PAS_ASSERT(!pas_mul_uint32_overflow(array->capacity, 2, &new_capacity));
        else
            new_capacity = 2;

        new_array = (filc_ptr*)bmalloc_allocate(sizeof(filc_ptr) * new_capacity);
        memcpy(new_array, array->array, sizeof(filc_ptr) * array->size);

        bmalloc_deallocate(array->array);
        array->array = new_array;
        array->capacity = new_capacity;
        PAS_ASSERT(array->size < array->capacity);
    }

    filc_flight_ptr_store(my_thread, array->array + array->size++, ptr);
}

filc_ptr filc_ptr_array_get(filc_thread* my_thread, filc_ptr_array* array, size_t index)
{
    PAS_ASSERT(index < array->size);
    return filc_flight_ptr_load(my_thread, array->array + index);
}

PAS_NEVER_INLINE void filc_object_array_impl_enlarge(filc_object_array_impl* array,
                                                     size_t anticipated_size,
                                                     pas_heap_ref* heap)
{
    PAS_ASSERT(anticipated_size > array->objects_capacity);
    
    filc_object** new_objects;
    size_t new_objects_capacity;
    PAS_ASSERT(!pas_mul_uintptr_overflow(anticipated_size, 3, &new_objects_capacity));
    new_objects_capacity /= 2;
    PAS_ASSERT(new_objects_capacity > array->objects_capacity);
    PAS_ASSERT(new_objects_capacity >= anticipated_size);
    size_t total_size;
    PAS_ASSERT(!pas_mul_uintptr_overflow(new_objects_capacity, sizeof(filc_object*), &total_size));
    new_objects = (filc_object**)bmalloc_iso_allocate_array_by_size(heap, total_size);
    /* These need to be ptr-safe atomic memcpy's and memset's, because we could get our hands
       on an array backing store that is being cowboyed. */
    filc_low_level_ptr_safe_memcpy(
        new_objects, array->objects, array->num_objects * sizeof(filc_object*));
    filc_low_level_ptr_safe_bzero(
        new_objects + array->num_objects,
        (new_objects_capacity - array->num_objects) * sizeof(filc_object*));
    bmalloc_deallocate(array->objects);
    array->objects = new_objects;
    array->objects_capacity = new_objects_capacity;
    pas_store_store_fence();
}

void filc_object_array_impl_push_all(filc_object_array_impl* to, filc_object_array_impl* from,
                                     pas_heap_ref* heap)
{
    size_t new_num_objects;
    PAS_ASSERT(!pas_add_uintptr_overflow(from->num_objects, to->num_objects, &new_num_objects));
    filc_object_array_impl_enlarge_if_necessary(to, new_num_objects, heap);
    filc_low_level_ptr_safe_memcpy(
        to->objects + to->num_objects, from->objects, sizeof(filc_object*) * from->num_objects);
    to->num_objects += from->num_objects;
}

void filc_object_array_impl_pop_all_from_and_push_to(filc_object_array_impl* from,
                                                     filc_object_array_impl* to,
                                                     pas_heap_ref* heap)
{
    if (!from->num_objects)
        return;

    if (!to->num_objects) {
        filc_object_array_impl tmp;
        tmp = *to;
        *to = *from;
        *from = tmp;
        PAS_ASSERT(!from->num_objects);
        return;
    }

    filc_object_array_impl_push_all(to, from, heap);
    filc_object_array_impl_reset(from);
}

void filc_object_array_impl_pop_n_from_and_push_to(filc_object_array_impl* from,
                                                   filc_object_array_impl* to,
                                                   size_t n,
                                                   pas_heap_ref* heap)
{
    PAS_ASSERT(n <= from->num_objects);

    filc_object_array_impl_enlarge_if_necessary(to, to->num_objects + n, heap);
    filc_low_level_ptr_safe_memcpy(
        to->objects + to->num_objects, from->objects + from->num_objects - n,
        n * sizeof(filc_object*));
    to->num_objects += n;
    from->num_objects -= n;
}

void filc_object_array_impl_reset(filc_object_array_impl* array)
{
    filc_object_array_impl_destruct(array);
    filc_object_array_impl_construct(array);
}

static PAS_NEVER_INLINE void native_frame_enlarge(filc_native_frame* frame)
{
    uintptr_t* new_array;
    unsigned new_capacity;

    PAS_TESTING_ASSERT(frame->size == frame->capacity);

    new_capacity = frame->capacity << 1;
    PAS_ASSERT(new_capacity > frame->capacity);

    new_array = (uintptr_t*)bmalloc_allocate(sizeof(uintptr_t) * new_capacity);
    memcpy(new_array, frame->array, sizeof(uintptr_t) * frame->size);

    if (frame->array != frame->inline_array)
        bmalloc_deallocate(frame->array);

    frame->array = new_array;
    frame->capacity = new_capacity;

    PAS_TESTING_ASSERT(frame->size < frame->capacity);
}

static PAS_ALWAYS_INLINE void native_frame_add_impl(filc_native_frame* frame, uintptr_t encoded_ptr)
{
    PAS_TESTING_ASSERT(
        (encoded_ptr & FILC_NATIVE_FRAME_PTR_MASK) == FILC_NATIVE_FRAME_TRACKED_PTR ||
        (encoded_ptr & FILC_NATIVE_FRAME_PTR_MASK) == FILC_NATIVE_FRAME_BMALLOC_PTR);

    if (frame->size >= frame->capacity)
        native_frame_enlarge(frame);

    frame->array[frame->size++] = encoded_ptr;
}

void filc_native_frame_add(filc_native_frame* frame, filc_object* object)
{
    PAS_TESTING_ASSERT(!frame->locked);
    
    if (!object)
        return;

    native_frame_add_impl(frame, (uintptr_t)object | FILC_NATIVE_FRAME_TRACKED_PTR);
}

void filc_native_frame_defer_bmalloc_deallocate(filc_native_frame* frame, void* bmalloc_object)
{
    PAS_TESTING_ASSERT(!frame->locked);

    if (!bmalloc_object)
        return;

    native_frame_add_impl(frame, (uintptr_t)bmalloc_object | FILC_NATIVE_FRAME_BMALLOC_PTR);
}

void filc_thread_track_object(filc_thread* my_thread, filc_object* object)
{
    PAS_TESTING_ASSERT(my_thread == filc_get_my_thread());
    PAS_TESTING_ASSERT(my_thread->state & FILC_THREAD_STATE_ENTERED);
    PAS_TESTING_ASSERT(my_thread->top_native_frame);
    filc_native_frame_add(my_thread->top_native_frame, object);
}

void filc_defer_bmalloc_deallocate(filc_thread* my_thread, void* bmalloc_object)
{
    PAS_TESTING_ASSERT(my_thread == filc_get_my_thread());
    PAS_TESTING_ASSERT(my_thread->state & FILC_THREAD_STATE_ENTERED);
    PAS_TESTING_ASSERT(my_thread->top_native_frame);
    filc_native_frame_defer_bmalloc_deallocate(my_thread->top_native_frame, bmalloc_object);
}

void* filc_bmalloc_allocate_tmp(filc_thread* my_thread, size_t size)
{
    PAS_TESTING_ASSERT(my_thread == filc_get_my_thread());
    PAS_TESTING_ASSERT(my_thread->state & FILC_THREAD_STATE_ENTERED);
    void* result = bmalloc_allocate_zeroed(size);
    filc_defer_bmalloc_deallocate(my_thread, result);
    return result;
}

PAS_NEVER_INLINE void filc_pollcheck_slow(filc_thread* my_thread, const filc_origin* origin)
{
    PAS_ASSERT(my_thread == filc_get_my_thread());
    PAS_ASSERT(my_thread->state & FILC_THREAD_STATE_ENTERED);

    if (origin && my_thread->top_frame)
        my_thread->top_frame->origin = origin;

    /* This could be made more efficient, but even if it was, we'd need to have an exit path for the
       STOP_REQUESTED case. */
    filc_exit(my_thread);
    filc_enter(my_thread);
}

void filc_pollcheck_outline(filc_thread* my_thread, const filc_origin* origin)
{
    filc_pollcheck(my_thread, origin);
}

static void stop_thread_allocators(filc_thread* my_thread)
{
    unsigned index;
    for (index = FILC_THREAD_NUM_ALLOCATORS; index--;)
        verse_local_allocator_stop(filc_thread_allocator(my_thread, index));
}

void filc_thread_stop_allocators(filc_thread* my_thread)
{
    filc_thread_assert_participates_in_pollchecks(my_thread);

    pas_thread_local_cache_node* node = my_thread->tlc_node;
    uint64_t version = my_thread->tlc_node_version;
    if (node && version)
        verse_heap_thread_local_cache_node_stop_local_allocators(node, version);

    stop_thread_allocators(my_thread->exec);
}

void filc_thread_clean_up_after_marking(filc_thread* my_thread)
{
    filc_thread_assert_participates_in_pollchecks(my_thread);

    if (PAS_ENABLE_TESTING)
        filc_thread_mark_roots(my_thread, FUGC_DONT_MARKER, NULL);
        
    if (filc_mark_stack_num_objects(&my_thread->mark_stack)) {
        pas_log("Non-empty thread mark stack at start of sweep! Objects:\n");
        size_t index;
        for (index = 0; index < filc_mark_stack_num_objects(&my_thread->mark_stack); ++index) {
            filc_object_dump(filc_mark_stack_at(&my_thread->mark_stack, index), pas_log_stream);
            pas_log("\n");
        }
    }
    PAS_ASSERT(!filc_mark_stack_num_objects(&my_thread->mark_stack));
    filc_mark_stack_reset(&my_thread->mark_stack);

#if FILC_HAS_FIBER_CONTEXT
    filc_raw_ptr_array_reset(&my_thread->grey_fibers);
#endif /* FILC_HAS_FIBER_CONTEXT */
}

void filc_thread_assert_no_grey_fibers(filc_thread* my_thread)
{
#if FILC_HAS_FIBER_CONTEXT
    PAS_ASSERT(!my_thread->grey_fibers.size);
#else /* FILC_HAS_FIBER_CONTEXT -> so !FILC_HAS_FIBER_CONTEXT */
    PAS_UNUSED_PARAM(my_thread);
#endif /* FILC_HAS_FIBER_CONTEXT -> so end of !FILC_HAS_FIBER_CONTEXT */
}

void filc_thread_donate(filc_thread* my_thread)
{
    filc_thread_assert_participates_in_pollchecks(my_thread);

    fugc_donate(&my_thread->mark_stack);
}

static void dump_signals_mask(void)
{
    pas_log("Signals mask:");
    sigset_t oldset;
    pthread_sigmask(0, NULL, &oldset);
    for (int sig = 1; sig < 32; ++sig) {
        if (sigismember(&oldset, sig))
            pas_log(" %d", sig);
    }
    pas_log("\n");
}

static void signal_pizlonator(int signum, siginfo_t* info, void* context)
{
    PAS_UNUSED_PARAM(context);
    
    static const bool verbose = false;

    if (verbose)
        pas_log("received signal %d\n", signum);

    PAS_ASSERT(info);
    PAS_ASSERT((unsigned)signum <= FILC_MAX_USER_SIGNUM);
    PAS_ASSERT(signum == info->si_signo);
    PAS_ASSERT(signum);
    filc_thread* thread = filc_get_my_thread();

    char stack_slot;
    if ((char*)&stack_slot < (char*)thread->stack_limit)
        filc_stack_overflow_failure_impl();

    /* We're running on a thread that shouldn't be receiving signals or we're running in a thread
       that hasn't fully started.
       
       This shouldn't happen, because:
       
       - Service threads have all of our signals blocked from the start.
       
       - Newly created threads have signals blocked until they set the thread. */
    if (!thread) {
        pas_log("Received a user signal on non-user thread!\n");
        pas_log("Signum: %d\n", signum);
        dump_signals_mask();
    }
    PAS_ASSERT(thread);
    
    if ((thread->state & FILC_THREAD_STATE_ENTERED) || thread->special_signal_deferral_depth) {
        /* For all we know the user asked for a mask that allows us to recurse, hence the lock-freedom. */
        filc_defer_signal(thread, info);
        if (thread->special_signal_deferral_depth) {
            thread->carrier->have_deferred_signal_special = true;
            return;
        }
        for (;;) {
            uint8_t old_state = thread->state;
            PAS_ASSERT(old_state & FILC_THREAD_STATE_ENTERED);
            if (old_state & FILC_THREAD_STATE_DEFERRED_SIGNAL)
                break;
            uint8_t new_state = old_state | FILC_THREAD_STATE_DEFERRED_SIGNAL;
            if (pas_compare_and_swap_uint8_weak(&thread->state, old_state, new_state))
                break;
        }
        PAS_ASSERT(!thread->special_signal_deferral_depth);
        return;
    }

    /* We might be servicing a signal while we're in filc_exit(), right after we cleared the entered
       state, but right before we notified anyone.
       
       So, the GC thread could be waiting to STW right now, thinking that we haven't actually stopped
       the world. */
    broadcast_if_thread_stopped(thread);

    /* These shenanigans work only because if we ever grab the thread's lock, we are either entered
       (so we won't get here) or we block all signals (so we won't get here). */
    filc_enter(thread);
    /* Even if the signal mask allows the signal to recurse, at this point the signal_pizlonator
       will just count and defer. */

    if (verbose)
        pas_log("calling signal handler from pizlonator\n");
    
    call_signal_handler(thread, filc_signal_table[signum], info);

    filc_exit(thread);
}

const filc_function_origin* filc_origin_get_function_origin(const filc_origin* origin)
{
    while (filc_origin_node_is_inline_frame(origin->origin_node))
        origin = &filc_origin_node_as_inline_frame(origin->origin_node)->origin;
    return filc_origin_node_as_function_origin(origin->origin_node);
}

const filc_origin* filc_origin_next_inline(const filc_origin* origin)
{
    if (filc_origin_node_is_inline_frame(origin->origin_node))
        return &filc_origin_node_as_inline_frame(origin->origin_node)->origin;
    return NULL;
}

void filc_origin_dump_self(const filc_origin* origin, pas_stream* stream)
{
    Dl_info dl_info;
    if (dladdr(origin, &dl_info)) {
        if (dl_info.dli_fname) {
            const char* dso_name = dl_info.dli_fname;
            const char* last_slash = strrchr(dso_name, '/');
            if (last_slash && last_slash[1])
                dso_name = last_slash + 1;
            pas_stream_printf(stream, "(%s) ", dso_name);
        }
    }
    if (origin) {
        PAS_ASSERT(origin->origin_node);
        if (origin->origin_node->filename)
            pas_stream_printf(stream, "%s", origin->origin_node->filename);
        else
            pas_stream_printf(stream, "<somewhere>");
        if (origin->line) {
            pas_stream_printf(stream, ":%u", origin->line);
            if (origin->column)
                pas_stream_printf(stream, ":%u", origin->column);
        }
        if (origin->origin_node->function)
            pas_stream_printf(stream, ": %s", origin->origin_node->function);
    } else {
        /* FIXME: Maybe just assert that this doesn't happen? */
        pas_stream_printf(stream, "<null origin>");
    }
}

void filc_origin_dump_all_inline(const filc_origin* origin, const char* separator, pas_stream* stream)
{
    bool comma = false;
    for (; origin; origin = filc_origin_next_inline(origin)) {
        pas_stream_print_comma(stream, &comma, separator);
        filc_origin_dump_self(origin, stream);
    }
}

void filc_special_type_dump(filc_special_type type, pas_stream* stream)
{
    switch (type) {
    case FILC_SPECIAL_TYPE_NONE:
        pas_stream_printf(stream, "none");
        return;
    case FILC_SPECIAL_TYPE_THREAD:
        pas_stream_printf(stream, "thread");
        return;
    case FILC_SPECIAL_TYPE_PTR_TABLE:
        pas_stream_printf(stream, "ptr_table");
        return;
    case FILC_SPECIAL_TYPE_EXACT_PTR_TABLE:
        pas_stream_printf(stream, "exact_ptr_table");
        return;
    case FILC_SPECIAL_TYPE_FUNCTION:
        pas_stream_printf(stream, "function");
        return;
    case FILC_SPECIAL_TYPE_SIGNAL_HANDLER:
        pas_stream_printf(stream, "signal_handler");
        return;
    case FILC_SPECIAL_TYPE_PTR_TABLE_ARRAY:
        pas_stream_printf(stream, "ptr_table_array");
        return;
    case FILC_SPECIAL_TYPE_DL_HANDLE:
        pas_stream_printf(stream, "dl_handle");
        return;
    case FILC_SPECIAL_TYPE_JMP_BUF:
        pas_stream_printf(stream, "jmp_buf");
        return;
    case FILC_SPECIAL_TYPE_WEAK:
        pas_stream_printf(stream, "weak");
        return;
    case FILC_SPECIAL_TYPE_WEAK_MAP:
        pas_stream_printf(stream, "weak_map");
        return;
    case FILC_SPECIAL_TYPE_FINALIZER_QUEUE:
        pas_stream_printf(stream, "finalizer_queue");
        return;
    case FILC_SPECIAL_TYPE_FIBER_CONTEXT:
        pas_stream_printf(stream, "fiber_context");
        return;
    case FILC_SPECIAL_TYPE_LLVM_JIT:
        pas_stream_printf(stream, "llvm_jit");
        return;
    default:
        pas_stream_printf(stream, "?%u", (unsigned)type);
        return;
    }
}

char* filc_special_type_to_new_string(filc_special_type type)
{
    pas_allocation_config allocation_config;
    bmalloc_initialize_allocation_config(&allocation_config);
    pas_string_stream stream;
    pas_string_stream_construct(&stream, &allocation_config);
    filc_special_type_dump(type, &stream.base);
    return pas_string_stream_take_string(&stream);
}

void filc_object_flags_dump_with_comma(filc_object_flags flags, bool* comma, pas_stream* stream)
{
    if (flags & FILC_OBJECT_FLAG_FREE) {
        pas_stream_print_comma(stream, comma, ",");
        pas_stream_printf(stream, "free");
    }
    if (filc_object_flags_is_special(flags)) {
        pas_stream_print_comma(stream, comma, ",");
        pas_stream_printf(stream, "special(");
        filc_special_type_dump(filc_object_flags_special_type(flags), stream);
        pas_stream_printf(stream, ")");
    }
    if (flags & FILC_OBJECT_FLAG_GLOBAL) {
        pas_stream_print_comma(stream, comma, ",");
        pas_stream_printf(stream, "global");
    }
    if (flags & FILC_OBJECT_FLAG_GLOBAL_AUX) {
        pas_stream_print_comma(stream, comma, ",");
        pas_stream_printf(stream, "global_aux");
    }
    if (flags & FILC_OBJECT_FLAG_MMAP) {
        pas_stream_print_comma(stream, comma, ",");
        pas_stream_printf(stream, "mmap");
    }
    if (flags & FILC_OBJECT_FLAG_READONLY) {
        pas_stream_print_comma(stream, comma, ",");
        pas_stream_printf(stream, "readonly");
    }
    if (flags & FILC_OBJECT_FLAG_WEAK_KEY) {
        pas_stream_print_comma(stream, comma, ",");
        pas_stream_printf(stream, "weak_key");
    }
    if (filc_object_flags_is_aligned(flags)) {
        pas_stream_print_comma(stream, comma, ",");
        pas_stream_printf(stream, "aligned(%zu)", filc_object_flags_alignment(flags));
    }
}

void filc_object_flags_dump(filc_object_flags flags, pas_stream* stream)
{
    if (!flags) {
        pas_stream_printf(stream, "none");
        return;
    }
    bool comma = false;
    filc_object_flags_dump_with_comma(flags, &comma, stream);
}

void filc_object_dump(filc_object* object, pas_stream* stream)
{
    static const bool verbose = false;
    
    if (!object) {
        pas_stream_printf(stream, "<null>");
        return;
    }
    if (filc_object_is_special(object))
        pas_stream_printf(stream, "aux=%p", filc_object_aux_ptr(object));
    else {
        pas_stream_printf(stream, "%p,%p", filc_object_lower(object), filc_object_upper(object));
        if (filc_object_aux_ptr(object))
            pas_stream_printf(stream, ",aux=%p", filc_object_aux_ptr(object));
    }
    bool comma = true;
    filc_object_flags_dump_with_comma(filc_object_get_flags(object), &comma, stream);
}

void filc_ptr_dump(filc_ptr ptr, pas_stream* stream)
{
    pas_stream_printf(stream, "%p,", filc_ptr_ptr(ptr));
    filc_object_dump(filc_ptr_object(ptr), stream);
}

void filc_ptr_contents_dump(filc_ptr ptr, pas_stream* stream)
{
    filc_ptr_dump(ptr, stream);
    pas_stream_printf(stream, ":[");
    bool comma = false;
    filc_ptr cursor;
    for (cursor = filc_ptr_with_ptr(ptr, filc_ptr_lower(ptr));
         filc_ptr_ptr(cursor) < filc_ptr_upper(cursor);
         cursor = filc_ptr_with_offset(cursor, FILC_WORD_SIZE)) {
        pas_stream_print_comma(stream, &comma, " ");
        pas_stream_printf(stream, "+%zu:", (size_t)filc_ptr_offset(cursor));
        filc_ptr value = filc_load_ptr_with_manual_tracking(cursor, 0);
        if (filc_ptr_is_boxed_int(value)) {
            pas_stream_printf(stream, "%p", filc_ptr_ptr(value));
            continue;
        }
        filc_ptr_dump(value, stream);
    }
    pas_stream_printf(stream, "]");
}

static char* ptr_to_new_string_impl(filc_ptr ptr, pas_allocation_config* allocation_config)
{
    pas_string_stream stream;
    pas_string_stream_construct(&stream, allocation_config);
    filc_ptr_dump(ptr, &stream.base);
    return pas_string_stream_take_string(&stream);
}

char* filc_object_to_new_string(filc_object* object)
{
    pas_allocation_config allocation_config;
    bmalloc_initialize_allocation_config(&allocation_config);
    pas_string_stream stream;
    pas_string_stream_construct(&stream, &allocation_config);
    filc_object_dump(object, &stream.base);
    return pas_string_stream_take_string(&stream);
}

char* filc_ptr_to_new_string(filc_ptr ptr)
{
    pas_allocation_config allocation_config;
    bmalloc_initialize_allocation_config(&allocation_config);
    return ptr_to_new_string_impl(ptr, &allocation_config);
}

char* filc_ptr_contents_to_new_string(filc_ptr ptr)
{
    pas_allocation_config allocation_config;
    bmalloc_initialize_allocation_config(&allocation_config);
    pas_string_stream stream;
    pas_string_stream_construct(&stream, &allocation_config);
    filc_ptr_contents_dump(ptr, &stream.base);
    return pas_string_stream_take_string(&stream);
}

filc_ptr filc_load_ptr_atomic_with_manual_tracking_outline(filc_ptr ptr)
{
    return filc_load_ptr_atomic_with_manual_tracking(ptr, 0);
}

void filc_store_ptr_atomic_outline(filc_thread* my_thread, filc_ptr ptr, filc_ptr value)
{
    filc_store_ptr_atomic(my_thread, ptr, 0, value);
}

bool filc_weak_cas_ptr(filc_thread* my_thread, filc_ptr ptr, ptrdiff_t offset,
                       filc_ptr expected, filc_ptr new_value)
{
    ptr = filc_ptr_with_offset(ptr, offset);
    filc_check_native_access(ptr, sizeof(void*), filc_write_access);
    filc_lower_or_box* lower_or_box_ptr = filc_ptr_ensure_lower_or_box_ptr(my_thread, ptr);
    filc_store_barrier(my_thread, filc_ptr_object(new_value));
    for (;;) {
        filc_lower_or_box lower_or_box = filc_lower_or_box_load(lower_or_box_ptr);
        bool did_succeed;
        if (filc_lower_or_box_is_box(lower_or_box)) {
            did_succeed = filc_atomic_box_cas_weak_without_barrier(
                filc_lower_or_box_get_box(lower_or_box), expected, new_value);
        } else if (*(void**)filc_ptr_ptr(ptr) != filc_ptr_ptr(expected))
            return false;
        else {
            if (!filc_lower_or_box_cas_weak_unbarriered(
                    lower_or_box_ptr, lower_or_box,
                    filc_lower_or_box_create_box(
                        filc_atomic_box_create_for_ptr_store(my_thread, new_value))))
                continue;
            did_succeed = true;
        }
        if (did_succeed) {
            pas_store_store_fence();
            *(void**)filc_ptr_ptr(ptr) = filc_ptr_ptr(new_value);
        }
        return did_succeed;
    }
}

filc_ptr filc_strong_cas_ptr_with_manual_tracking(
    filc_thread* my_thread, filc_ptr ptr, ptrdiff_t offset, filc_ptr expected, filc_ptr new_value)
{
    ptr = filc_ptr_with_offset(ptr, offset);
    filc_check_native_access(ptr, sizeof(void*), filc_write_access);
    filc_lower_or_box* lower_or_box_ptr = filc_ptr_ensure_lower_or_box_ptr(my_thread, ptr);
    filc_store_barrier(my_thread, filc_ptr_object(new_value));
    for (;;) {
        filc_lower_or_box lower_or_box = filc_lower_or_box_load(lower_or_box_ptr);
        filc_ptr old_value;
        if (filc_lower_or_box_is_box(lower_or_box)) {
            old_value = filc_atomic_box_cas_strong_without_barrier(
                filc_lower_or_box_get_box(lower_or_box), expected, new_value);
        } else {
            void* old_ptr = *(void**)filc_ptr_ptr(ptr);
            if (old_ptr != filc_ptr_ptr(expected)) {
                old_value = filc_ptr_create_with_lower_and_ptr_and_manual_tracking(
                    filc_lower_or_box_get_lower(lower_or_box), old_ptr);
            } else {
                if (!filc_lower_or_box_cas_weak_unbarriered(
                        lower_or_box_ptr, lower_or_box,
                        filc_lower_or_box_create_box(
                            filc_atomic_box_create_for_ptr_store(my_thread, new_value))))
                    continue;
                old_value = filc_ptr_create_with_lower_and_ptr_and_manual_tracking(
                    filc_lower_or_box_get_lower(lower_or_box), filc_ptr_ptr(expected));
            }
        }
        if (filc_ptr_ptr(old_value) == filc_ptr_ptr(expected))
            *(void**)filc_ptr_ptr(ptr) = filc_ptr_ptr(new_value);
        return old_value;
    }
}

filc_ptr filc_xchg_ptr_with_manual_tracking(
    filc_thread* my_thread, filc_ptr ptr, ptrdiff_t offset, filc_ptr new_value)
{
    for (;;) {
        filc_ptr result = filc_load_ptr_atomic_with_manual_tracking(ptr, offset);
        if (filc_weak_cas_ptr(my_thread, ptr, offset, result, new_value))
            return result;
    }
}

void filc_thread_ensure_cc_outline_buffer_slow(filc_thread* my_thread, size_t size)
{
    PAS_ASSERT(size > my_thread->cc_outline_size);
    PAS_ASSERT(pas_is_aligned(size, FILC_WORD_SIZE));
    size = pas_round_up_to_power_of_2(size, FILC_CC_ALIGNMENT);
    bmalloc_deallocate(my_thread->cc_outline_buffer);
    bmalloc_deallocate(my_thread->cc_outline_aux_buffer);
    my_thread->cc_outline_buffer = (char*)bmalloc_allocate_with_alignment(size, FILC_CC_ALIGNMENT);
    my_thread->cc_outline_aux_buffer = (char*)bmalloc_allocate_with_alignment(size, FILC_CC_ALIGNMENT);
    pas_zero_memory(my_thread->cc_outline_buffer, size);
    pas_zero_memory(my_thread->cc_outline_aux_buffer, size);
    my_thread->cc_outline_size = size;
}

void filc_cc_cursor_dump(filc_cc_cursor cursor, pas_stream* stream)
{
    pas_stream_printf(stream, "%zu,%zu", cursor.offset, cursor.size);
}

char* filc_cc_cursor_to_new_string(filc_cc_cursor cursor)
{
    pas_allocation_config allocation_config;
    bmalloc_initialize_allocation_config(&allocation_config);
    pas_string_stream stream;
    pas_string_stream_construct(&stream, &allocation_config);
    filc_cc_cursor_dump(cursor, &stream.base);
    return pas_string_stream_take_string(&stream);
}

static PAS_NEVER_INLINE void barrier_slowest_path_impl(filc_thread* my_thread, filc_object* object)
{
    PAS_TESTING_ASSERT(my_thread == filc_get_my_thread());
    PAS_TESTING_ASSERT(my_thread->state & FILC_THREAD_STATE_ENTERED);
    fugc_mark_slow(&my_thread->carrier->mark_stack, object);
    if (filc_mark_stack_num_objects(&my_thread->carrier->mark_stack) > 100
        || !filc_mark_stack_num_objects(&fugc_global_stack))
        fugc_try_donate(&my_thread->carrier->mark_stack);
}

static PAS_ALWAYS_INLINE void barrier_impl(filc_thread* my_thread, filc_object* object)
{
    PAS_TESTING_ASSERT(my_thread == filc_get_my_thread());
    PAS_TESTING_ASSERT(my_thread->state & FILC_THREAD_STATE_ENTERED);
    /* NOTE: We do not do the leaf marking optimization here because of the following race:
       
       One thread does:

       T1. Allocate aux just before barrier is enabled and shove it into object X.
       
       And another thread does:
       
       T2. Mark object X in response to barriers being enabled.
       
       And imagine that happens right as the barrier is being enabled, so T1 doesn't see the barrier
       being enabled yet (and that means that we're allocating white, since black allocation is after
       barrier enablement) while T2 does see the barrier being enabled.
       
       What could happen is that T2 doesn't see that X has an aux, so it leaf-marks it.
       
       Then, we have an aux that never gets marked!
       
       The easiest way to fix this is to just turn off the leaf marking optimization in the barrier.
       But, we could be more precise if we really wanted - for example, we could just turn off the
       leaf marking in the barrier when we haven't yet acknowledged the first soft handshake (the one
       after the barrier is enabled). */
    if (PAS_LIKELY(fugc_mark_fast(object) == fugc_mark_fast_already_marked))
        return;
    barrier_slowest_path_impl(my_thread, object);
}

PAS_NEVER_INLINE void filc_barrier_slow(filc_thread* my_thread, filc_object* object)
{
    barrier_impl(my_thread, object);
}

PAS_NEVER_INLINE void filc_store_barrier_for_lower_slow(filc_thread* my_thread, void* lower)
{
    barrier_impl(my_thread, filc_object_for_lower_not_null(lower));
}

PAS_NEVER_INLINE bool filc_weak_load_barrier_slow(filc_thread* my_thread, filc_object* object)
{
    for (;;) {
        /* NOTE: we will only reloop if we had been filc_terminating. */
        if (filc_non_free_object_is_live_for_weak(object, FUGC_MARKER))
            return true;
        /* Now we know that the object is not marked. */
        switch (filc_current_marking_state) {
        case filc_not_marking:
            if (fugc_has_unfinished_census) {
                /* The mark bits check above is totally unordered with respect to our checks of
                   filc_current_marking_state and fugc_has_unfinished_census. That's a problem
                   here.

                   The GC marks everything that is live according to the soft handshake before it
                   commits to termination (the CAS that turns filc_terminating into
                   filc_not_marking), and that commit publishes those marks. Also, other mutators
                   may run store barriers that mark objects right up until they acknowledge the
                   termination handshake themselves, so marking can even be concurrent with the
                   commit. But since our loads are unordered, we could have loaded the mark bits
                   before some such mark happened, while loading the marking state after the
                   commit that the mark happens before. In that case, we would wrongly conclude
                   that the object is dead, and return false even though the object is live.

                   We fix this by re-checking the mark bits after a fence. The fence ensures that
                   our re-check happens after our observation of the commit, and the commit's
                   release semantics ensure that the re-check observes all marks that happened
                   before the commit. After the commit, no new marks can happen, since marking
                   barriers only mark if they believe that we are still marking. So if the
                   re-check says that the object is unmarked, then it is truly dead. */
                pas_fence();
                if (filc_non_free_object_is_live_for_weak(object, FUGC_MARKER))
                    return true;
                return false;
            }
            return true;
        case filc_marking:
            filc_barrier_slow(my_thread, object);
            return true;
        case filc_terminating:
            pas_compare_and_swap_uint32_weak((uint32_t*)&filc_current_marking_state,
                                             (unsigned)filc_terminating,
                                             (unsigned)filc_marking);
            break;
        default:
            PAS_ASSERT(!"Should not be reached");
            break;
        }
    }
}

PAS_NO_RETURN PAS_NEVER_INLINE void filc_check_native_access_fail(filc_ptr ptr,
                                                                  size_t size_and_alignment,
                                                                  filc_access_kind kind)
{
    PAS_ASSERT(pas_is_power_of_2(size_and_alignment));
    PAS_ASSERT(size_and_alignment <= FILC_WORD_SIZE);
    FILC_CHECK(
        filc_ptr_lower(ptr),
        NULL,
        "cannot %s pointer with null object (ptr = %s).",
        filc_access_kind_get_string(kind), filc_ptr_to_new_string(ptr));
    FILC_CHECK(
        pas_is_aligned((uintptr_t)filc_ptr_ptr(ptr), size_and_alignment),
        NULL,
        "alignment requirement of %zu bytes not met; in this case ptr %% %zu = %zu (ptr = %s).",
        size_and_alignment, size_and_alignment, (size_t)filc_ptr_ptr(ptr) % size_and_alignment,
        filc_ptr_to_new_string(ptr));
    if (kind == filc_write_access) {
        FILC_CHECK(
            !(filc_object_get_flags(filc_ptr_object(ptr)) & FILC_OBJECT_FLAG_READONLY),
            NULL,
            "cannot write to read-only object (ptr = %s).",
            filc_ptr_to_new_string(ptr));
    }
    /* At this point we know that we have to be out of bounds. */
    FILC_CHECK(
        filc_ptr_ptr(ptr) >= filc_ptr_lower(ptr),
        NULL,
        "cannot %s pointer with ptr < lower (ptr = %s).", 
        filc_access_kind_get_string(kind), filc_ptr_to_new_string(ptr));

    FILC_CHECK(
        filc_ptr_ptr(ptr) < filc_ptr_upper(ptr),
        NULL,
        "cannot %s pointer with ptr >= upper (ptr = %s).",
        filc_access_kind_get_string(kind), filc_ptr_to_new_string(ptr));

    PAS_UNREACHABLE();
}

/* Just checks bounds, but assumes that you do a type check or at least an accessibility (not free
   or special) check. */
#define CHECK_BOUNDS_FAST(raw_ptr, lower, upper, count, fail) do { \
        char* my_raw_ptr = (raw_ptr); \
        char* my_upper = (upper); \
        if (my_raw_ptr < (lower) || \
            my_raw_ptr >= my_upper || \
            (count) > (size_t)(my_upper - my_raw_ptr)) \
            fail; \
    } while (false)

#define CHECK_ACCESSIBLE_FAST(object, fail) do { \
        if ((filc_object_get_flags(object) & (FILC_OBJECT_FLAG_FREE | \
                                              FILC_OBJECT_FLAGS_SPECIAL_MASK))) \
            fail; \
    } while (false)

/* Also checks that the object isn't free or special, just because it's cheap to do such a check. */
#define CHECK_WRITE_FAST(object, fail) do { \
        if ((filc_object_get_flags(object) & (FILC_OBJECT_FLAG_READONLY | \
                                              FILC_OBJECT_FLAG_FREE | \
                                              FILC_OBJECT_FLAGS_SPECIAL_MASK))) \
            fail; \
    } while (false)

void filc_check_access_special(filc_ptr ptr, filc_special_type special_type)
{
    PAS_TESTING_ASSERT(filc_special_type_is_valid(special_type));
    
    if (PAS_ENABLE_TESTING)
        filc_validate_ptr(ptr, NULL);

    /* FIXME: Optimize this so the fact path is inline and doesn't have the FILC_CHECK logic. */

    FILC_CHECK(
        filc_ptr_object(ptr),
        NULL,
        "cannot access pointer with null object (ptr = %s).",
        filc_ptr_to_new_string(ptr));

    /* This check is only to make the error reporting better, it's totally subsumed by the next
       check. */
    FILC_CHECK(
        filc_object_is_special(filc_ptr_object(ptr)),
        NULL,
        "cannot access pointer as %s, object isn't even special (ptr = %s).",
        filc_special_type_to_new_string(special_type), filc_ptr_to_new_string(ptr));
    
    FILC_CHECK(
        filc_object_special_type(filc_ptr_object(ptr)) == special_type,
        NULL,
        "cannot access pointer as %s, object has wrong special type (ptr = %s).",
        filc_special_type_to_new_string(special_type), filc_ptr_to_new_string(ptr));

    FILC_CHECK(
        filc_ptr_ptr(ptr) == filc_ptr_aux_ptr(ptr),
        NULL,
        "cannot access pointer as %s with ptr != aux (ptr = %s).", 
        filc_special_type_to_new_string(special_type), filc_ptr_to_new_string(ptr));
}

PAS_NO_RETURN void filc_cc_args_check_failure(size_t actual_size, size_t expected_size,
                                              const filc_origin* origin)
{
    filc_safety_panic(origin, "argument size mismatch (actual = %zu, expected = %zu).",
                      actual_size, expected_size);
}

PAS_NO_RETURN void filc_cc_rets_check_failure(size_t actual_size, size_t expected_size,
                                              const filc_origin* origin)
{
    filc_safety_panic(origin, "return size mismatch (actual = %zu, expected = %zu).",
                      actual_size, expected_size);
}

PAS_API PAS_NO_RETURN void filc_stack_overflow_failure_impl(void)
{
    filc_safety_panic(NULL, "stack overflow.");
}

static void check_not_free(filc_ptr ptr)
{
    FILC_CHECK(
        !(filc_object_get_flags(filc_ptr_object(ptr)) & FILC_OBJECT_FLAG_FREE),
        NULL,
        "cannot access pointer to free object (ptr = %s).",
        filc_ptr_to_new_string(ptr));
}

static void check_object_accessible(filc_object* object)
{
    FILC_CHECK(
        !(filc_object_get_flags(object) & (FILC_OBJECT_FLAG_FREE | FILC_OBJECT_FLAGS_SPECIAL_MASK)),
        NULL,
        "cannot access pointer to free or special object (object = %s).",
        filc_object_to_new_string(object));
}

static void check_accessible(filc_ptr ptr)
{
    FILC_CHECK(
        !(filc_object_get_flags(filc_ptr_object(ptr)) & (FILC_OBJECT_FLAG_FREE |
                                                         FILC_OBJECT_FLAGS_SPECIAL_MASK)),
        NULL,
        "cannot access pointer to free or special object (ptr = %s).",
        filc_ptr_to_new_string(ptr));
}

static PAS_ALWAYS_INLINE filc_ptr get_next_bytes_for_va_arg_impl(
    filc_ptr ptr_ptr, size_t size, size_t alignment)
{
    filc_ptr ptr_value;
    uintptr_t ptr_as_int;

    alignment = pas_max_uintptr(alignment, FILC_WORD_SIZE);

    /* In a perfect world, we'd track this pointer because logically we're doing a ptr store later on,
       and the ptr store may exit.
       
       But we expect this code to be a fast path, so we skip tracking and do something a bit shady.
       
       We load without tracking, and then avoid exiting by storing just the raw ptr back rather than
       storing the whole pointer. This totally avoids the exit. It's correct because if va_list is
       being used correctly then the capability will still be the same. At worst, if the user stores a
       different capability, then this will result in the user getting a trap.
       
       Some alternatives that I could have done:
       
       - I could push a native frame and do the tracking. Maybe it's not even a slowdown to do that.
       
       - I could have a special place in filc_thread to stash capabilities that are need to be tracked
         cheaply.
       
       - I could have filc_store_ptr track the value part of the pointer on the slow path that
         allocates the aux. This would probably be even more shady, in practive, than what I'm
         doing. */
    ptr_value = filc_load_ptr_with_manual_tracking(ptr_ptr, 0);
    ptr_as_int = (uintptr_t)filc_ptr_ptr(ptr_value);
    ptr_as_int = pas_round_up_to_power_of_2(ptr_as_int, alignment);

    filc_ptr result = filc_ptr_with_ptr(ptr_value, (void*)ptr_as_int);
    filc_check_read(result, size); /* Doesn't have to be a check_aligned_read because we already
                                      forced alignment. */

    filc_check_native_access(ptr_ptr, sizeof(void*), filc_write_access);
    *(void**)filc_ptr_ptr(ptr_ptr) = (char*)ptr_as_int + size;

    return result;
}

void* filc_get_next_bytes_for_va_arg(filc_ptr ptr_ptr, size_t size, size_t alignment)
{
    return filc_ptr_ptr(get_next_bytes_for_va_arg_impl(ptr_ptr, size, alignment));
}

filc_rest_ptr_pair filc_get_next_ptr_bytes_for_va_arg(filc_ptr ptr_ptr, size_t size, size_t alignment)
{
    filc_ptr result_ptr = get_next_bytes_for_va_arg_impl(ptr_ptr, size, alignment);

    filc_rest_ptr_pair result;
    result.raw_ptr = filc_ptr_ptr(result_ptr);

    char* aux_ptr = filc_ptr_aux_ptr(result_ptr);
    if (!aux_ptr)
        result.lower_or_box_ptr = NULL;
    else
        result.lower_or_box_ptr = (filc_lower_or_box*)(aux_ptr + filc_ptr_offset(result_ptr));
    
    return result;
}

static PAS_NO_RETURN PAS_NEVER_INLINE void ensure_aux_ptr_free_fail(filc_object* object)
{
    filc_safety_panic(NULL,
                      "attempt to create aux for free object %s.\n",
                      filc_object_to_new_string(object));
}

static PAS_ALWAYS_INLINE char* ensure_aux_ptr_slow_size_specialized(
    filc_thread* my_thread, filc_object* object, filc_exit_allowed_mode exit_allowed_mode,
    size_t size, filc_size_mode size_mode)
{
    static const bool verbose = false;
    static const bool not_atomic_hack = false;
    if (verbose) {
        pas_log("ensuring aux for ");
        filc_object_dump(object, pas_log_stream);
        pas_log("\n");
    }
    PAS_TESTING_ASSERT(object);
    PAS_TESTING_ASSERT(object != &filc_free_singleton);
    PAS_TESTING_ASSERT(my_thread->state & FILC_THREAD_STATE_ENTERED);
    PAS_TESTING_ASSERT(size);
    pas_allocation_result aux_ptr_result = filc_thread_allocate(my_thread, size);
    if (verbose) {
        pas_log("allocated aux at %p with size %zu, ending at %p\n",
                (void*)aux_ptr_result.begin, size, (char*)aux_ptr_result.begin + size);
    }
    if (!aux_ptr_result.zero_mode) {
        if (size_mode == filc_small_size || !exit_allowed_mode)
            filc_memset_small_word((void*)aux_ptr_result.begin, 0, size);
        else {
            /* It's wild that we have to do this, but it's really necessary, and it means that anytime
               we do a store, it's a safepoint.
               
               Fortunately, any object referenced from roots is guaranteed to be kept alive along with
               its aux. even if this exit happens, anything the compiler had been able to prove about
               objects referenced from locals will continue to be true.
                
               The only thing that the compiler can't reason about at all are barriers, but that was
               already true due to the fantastic properties of Phil's concurrent marking (even if you
               just allocated an object you still need a barrier). */
            filc_exit_with_allocation_root(my_thread, (void*)aux_ptr_result.begin);
            memset((void*)aux_ptr_result.begin, 0, size);
            filc_enter_with_allocation_root(my_thread, (void*)aux_ptr_result.begin);
        }
    }
    if (PAS_UNLIKELY(filc_current_marking_state))
        verse_heap_set_is_marked_relaxed((void*)aux_ptr_result.begin, true);
    for (;;) {
        uintptr_t aux = object->aux;
        PAS_TESTING_ASSERT(!(filc_aux_get_flags(aux) & FILC_OBJECT_FLAGS_SPECIAL_MASK));
        if (filc_aux_get_ptr(aux)) {
            if (verbose) {
                pas_log("object already has aux at %p: ", (void*)aux);
                filc_object_dump(object, pas_log_stream);
                pas_log("\n");
            }
            return filc_aux_get_ptr(aux);
        }
        if (PAS_UNLIKELY(filc_aux_get_flags(aux) & FILC_OBJECT_FLAG_FREE))
            ensure_aux_ptr_free_fail(object);
        if (not_atomic_hack) {
            object->aux = filc_aux_create(filc_aux_get_flags(aux), (char*)aux_ptr_result.begin);
            return (char*)aux_ptr_result.begin;
        }
        if (pas_compare_and_swap_uintptr_weak(
                &object->aux, aux, filc_aux_create(filc_aux_get_flags(aux),
                                                   (char*)aux_ptr_result.begin))) {
            if (verbose) {
                pas_log("created aux at %p: ", (void*)aux_ptr_result.begin);
                filc_object_dump(object, pas_log_stream);
                pas_log("\n");
            }
            return (char*)aux_ptr_result.begin;
        }
    }
}

static PAS_NEVER_INLINE char* ensure_aux_ptr_slow_large(filc_thread* my_thread, filc_object* object,
                                                        filc_exit_allowed_mode exit_allowed_mode,
                                                        size_t size)
{
    return ensure_aux_ptr_slow_size_specialized(
        my_thread, object, exit_allowed_mode, size, filc_large_size);
}

static PAS_NO_RETURN PAS_NEVER_INLINE void ensure_aux_ptr_zero_size(filc_object* object)
{
    filc_safety_panic(NULL,
                      "attempt to create aux for object with zero size %s.\n",
                      filc_object_to_new_string(object));
}

static PAS_ALWAYS_INLINE char* ensure_aux_ptr_slow_impl(filc_thread* my_thread, filc_object* object,
                                                        filc_exit_allowed_mode exit_allowed_mode)
{
    static const bool verbose = false;
    static const bool not_atomic_hack = false;
    if (verbose) {
        pas_log("ensuring aux for ");
        filc_object_dump(object, pas_log_stream);
        pas_log("\n");
    }
    PAS_TESTING_ASSERT(object);
    PAS_TESTING_ASSERT(object != &filc_free_singleton);
    PAS_TESTING_ASSERT(my_thread->state & FILC_THREAD_STATE_ENTERED);
    size_t size = filc_object_size_not_null(object);
    /* When freeing an object, there's a window of time when we might see the size being zero, but
       the free bit isn't set yet. There's no universe where we'd want to ensure aux for an object
       whose size was legitimately zero. Therefore, we do this check to guard against the race where
       we would succeed at CASing the aux into the object but allocate a zero-sized aux, resulting in
       access failures on this newly created aux (since in that case the rest of the access would have
       presumably already checked that it's in bounds of whatever the size was before it was
       freed). */
    if (PAS_UNLIKELY(!size))
        ensure_aux_ptr_zero_size(object);
    if (PAS_LIKELY(size <= FILC_MAX_BYTES_BETWEEN_POLLCHECKS)) {
        return ensure_aux_ptr_slow_size_specialized(
            my_thread, object, exit_allowed_mode, size, filc_small_size);
    }
    return ensure_aux_ptr_slow_large(my_thread, object, exit_allowed_mode, size);
}

char* filc_object_ensure_aux_ptr_slow(filc_thread* my_thread, filc_object* object)
{
    return ensure_aux_ptr_slow_impl(my_thread, object, filc_exit_allowed);
}

char* filc_object_ensure_aux_ptr_slow_without_exiting(filc_thread* my_thread, filc_object* object)
{
    return ensure_aux_ptr_slow_impl(my_thread, object, filc_exit_not_allowed);
}

char* filc_object_ensure_aux_ptr_outline(filc_thread* my_thread, filc_object* object)
{
    char* result = filc_object_aux_ptr(object);
    if (result)
        return result;
    return ensure_aux_ptr_slow_impl(my_thread, object, filc_exit_allowed);
}

filc_atomic_box* filc_atomic_box_create_for_ptr_store(filc_thread* my_thread, filc_ptr value)
{
    filc_atomic_box* result = (filc_atomic_box*)filc_thread_allocate(my_thread,
                                                                     sizeof(filc_atomic_box)).begin;
    /* We know that the ptr value is already barriered. */
    result->ptr = value;
    if (PAS_UNLIKELY(filc_current_marking_state))
        verse_heap_set_is_marked_relaxed(result, true);
    pas_store_store_fence();
    return result;
}

filc_object* filc_allocate_special_early_with_heap(size_t size, size_t alignment,
                                                   filc_special_type special_type, pas_heap* heap)
{
    /* NOTE: This cannot assert anything about the Fil-C thread because we do use this before any
       threads have been created. */

    /* NOTE: This must not exit, because we might hold rando locks while calling into this. */

    PAS_ASSERT(filc_special_type_is_valid(special_type));

    switch (special_type) {
    case FILC_SPECIAL_TYPE_FUNCTION:
    case FILC_SPECIAL_TYPE_SIGNAL_HANDLER:
    case FILC_SPECIAL_TYPE_PTR_TABLE_ARRAY:
    case FILC_SPECIAL_TYPE_DL_HANDLE:
    case FILC_SPECIAL_TYPE_JMP_BUF:
        PAS_ASSERT(heap == fugc_default_heap);
        break;
    case FILC_SPECIAL_TYPE_THREAD:
    case FILC_SPECIAL_TYPE_PTR_TABLE:
    case FILC_SPECIAL_TYPE_FINALIZER_QUEUE:
    case FILC_SPECIAL_TYPE_FIBER_CONTEXT:
        PAS_ASSERT(heap == fugc_destructor_heap);
        break;
    case FILC_SPECIAL_TYPE_LLVM_JIT:
        PAS_ASSERT(heap == fugc_default_heap || heap == fugc_destructor_heap);
        break;
    case FILC_SPECIAL_TYPE_WEAK:
        PAS_ASSERT(heap == fugc_census_heap);
        break;
    case FILC_SPECIAL_TYPE_WEAK_MAP:
        PAS_ASSERT(heap == fugc_census_and_destructor_heap);
        break;
    case FILC_SPECIAL_TYPE_EXACT_PTR_TABLE:
        PAS_ASSERT(heap == fugc_destructor_heap || heap == fugc_census_and_destructor_heap);
        break;
    default:
        PAS_ASSERT(!"Not a special type");
        break;
    }

    size_t total_size;
    size_t base_size;
    PAS_ASSERT(FILC_MINALIGN == sizeof(filc_object));
    if (alignment > FILC_MINALIGN)
        base_size = alignment;
    else
        base_size = sizeof(filc_object);
    PAS_ASSERT(!pas_add_uintptr_overflow(base_size, size, &total_size));

    pas_allocation_result allocation_result =
        verse_heap_allocate_with_alignment(heap, total_size, alignment);
    filc_log_align log_align;
    filc_object* result;
    if (alignment > FILC_MINALIGN) {
        filc_alignment_header_construct(NULL, (filc_alignment_header*)allocation_result.begin,
                                        alignment, NULL);
        result = (filc_object*)((char*)allocation_result.begin + alignment) - 1;
        log_align = pas_log2(alignment);
    } else {
        result = (filc_object*)allocation_result.begin;
        log_align = 0;
    }
    PAS_ASSERT((log_align & FILC_LOG_ALIGN_MASK) == log_align);
    filc_object_flags object_flags = filc_object_flags_create(0, special_type, log_align);
    result->upper = filc_object_lower_not_null(result);
    result->aux = filc_aux_create(object_flags, (char*)filc_object_lower(result));
    if (!allocation_result.zero_mode)
        pas_zero_memory(filc_object_lower(result), size);
    pas_store_store_fence();

    return result;
}

filc_object* filc_allocate_special_early(size_t size, size_t alignment,
                                         filc_special_type special_type)
{
    pas_heap* heap = NULL;
    switch (special_type) {
    case FILC_SPECIAL_TYPE_FUNCTION:
    case FILC_SPECIAL_TYPE_SIGNAL_HANDLER:
    case FILC_SPECIAL_TYPE_PTR_TABLE_ARRAY:
    case FILC_SPECIAL_TYPE_DL_HANDLE:
    case FILC_SPECIAL_TYPE_JMP_BUF:
        heap = fugc_default_heap;
        break;
    case FILC_SPECIAL_TYPE_THREAD:
    case FILC_SPECIAL_TYPE_PTR_TABLE:
    case FILC_SPECIAL_TYPE_FINALIZER_QUEUE:
    case FILC_SPECIAL_TYPE_FIBER_CONTEXT:
        heap = fugc_destructor_heap;
        break;
    case FILC_SPECIAL_TYPE_WEAK:
        heap = fugc_census_heap;
        break;
    case FILC_SPECIAL_TYPE_WEAK_MAP:
        heap = fugc_census_and_destructor_heap;
        break;
    case FILC_SPECIAL_TYPE_EXACT_PTR_TABLE:
        PAS_ASSERT(!"Exact ptr table needs to explicitly select a heap");
        break;
    case FILC_SPECIAL_TYPE_LLVM_JIT:
        PAS_ASSERT(!"LLVM JIT types need to explicitly select a heap");
        break;
    default:
        PAS_ASSERT(!"Not a special type");
        break;
    }
    return filc_allocate_special_early_with_heap(size, alignment, special_type, heap);
}

filc_object* filc_allocate_special(filc_thread* my_thread, size_t size, size_t alignment,
                                   filc_special_type special_type)
{
    PAS_TESTING_ASSERT(my_thread == filc_get_my_thread());
    PAS_TESTING_ASSERT(my_thread->state & FILC_THREAD_STATE_ENTERED);
    filc_object* result = filc_allocate_special_early(size, alignment, special_type);
    filc_thread_assert_object_allocation_color(my_thread, result);
    return result;
}

filc_object* filc_allocate_special_with_heap(filc_thread* my_thread, size_t size, size_t alignment,
                                             filc_special_type special_type, pas_heap* heap)
{
    PAS_TESTING_ASSERT(my_thread == filc_get_my_thread());
    PAS_TESTING_ASSERT(my_thread->state & FILC_THREAD_STATE_ENTERED);
    filc_object* result = filc_allocate_special_early_with_heap(size, alignment, special_type, heap);
    filc_thread_assert_object_allocation_color(my_thread, result);
    return result;
}

PAS_NEVER_INLINE PAS_NO_RETURN void filc_size_too_big(size_t size)
{
    filc_safety_panic(NULL, "attempt to allocate object that is too big (size = %zu).", size);
}

filc_object* filc_allocate_special_with_existing_payload(
    filc_thread* my_thread, void* payload, filc_special_type special_type)
{
    PAS_TESTING_ASSERT(my_thread == filc_get_my_thread());
    PAS_TESTING_ASSERT(my_thread->state & FILC_THREAD_STATE_ENTERED);
    PAS_ASSERT(special_type == FILC_SPECIAL_TYPE_FUNCTION ||
               special_type == FILC_SPECIAL_TYPE_DL_HANDLE);

    filc_object* result = (filc_object*)filc_thread_allocate(my_thread, sizeof(filc_object)).begin;
    result->upper = filc_object_lower_not_null(result);
    result->aux = filc_aux_create(
        filc_object_flags_create(0, special_type, 0),
        (char*)payload);
    pas_store_store_fence();
    return result;
}

static PAS_ALWAYS_INLINE filc_object* initialize_object_header(
    filc_thread* my_thread, void* allocation, size_t size, size_t alignment, size_t offset_to_payload,
    filc_object_flags object_flags, char* aux_ptr, filc_finalizer_queue* finalizer_queue)
{
    static const bool verbose = false;
    if (verbose) {
        pas_log("initializing new object with allocation at %p, payload at %p, size %zu, end at %p\n",
                allocation, (char*)allocation + offset_to_payload, size,
                (char*)allocation + offset_to_payload + size);
    }
    PAS_TESTING_ASSERT(pas_is_aligned(size, FILC_WORD_SIZE));
    PAS_TESTING_ASSERT(!filc_object_flags_is_special(object_flags));
    PAS_TESTING_ASSERT(!filc_object_flags_is_aligned(object_flags));
    if (finalizer_queue)
        PAS_TESTING_ASSERT(alignment >= sizeof(filc_object) + sizeof(filc_alignment_header));
    if (alignment > sizeof(filc_object)) {
        PAS_TESTING_ASSERT(offset_to_payload > sizeof(filc_object));
        PAS_TESTING_ASSERT(offset_to_payload >= sizeof(filc_object) + sizeof(filc_alignment_header));
        PAS_TESTING_ASSERT(offset_to_payload == alignment);
        filc_alignment_header_construct(
            my_thread, (filc_alignment_header*)allocation, alignment, finalizer_queue);
    }
    filc_object* result = filc_object_for_lower_not_null((char*)allocation + offset_to_payload);
    result->upper = (char*)(result + 1) + size;
    if (alignment > FILC_MINALIGN) {
        object_flags = filc_object_flags_create(
            object_flags, FILC_SPECIAL_TYPE_NONE, pas_log2(alignment));
        PAS_TESTING_ASSERT(filc_object_flags_alignment(object_flags) == alignment);
    }
    result->aux = filc_aux_create(object_flags, aux_ptr);
    return result;
}

static PAS_NEVER_INLINE filc_object* finish_allocate_large(
    filc_thread* my_thread, filc_object* result, size_t size, pas_zero_mode zero_mode,
    filc_object_flags object_flags)
{
    static const bool verbose = false;

    if (verbose)
        pas_log("allocated large %p %s\n", result, pas_zero_mode_get_string(zero_mode));

    if (zero_mode || (object_flags & FILC_OBJECT_FLAG_MMAP))
        pas_store_store_fence();
    else {
        filc_exit_with_allocation_root(my_thread, filc_object_mark_base(result));
        
        pas_zero_memory(filc_object_lower(result), size);
        
        pas_store_store_fence();
        
        filc_enter_with_allocation_root(my_thread, filc_object_mark_base(result));
    }
    return result;
}

static PAS_ALWAYS_INLINE filc_object* finish_allocate_small(filc_object* result, size_t size,
                                                            pas_zero_mode zero_mode,
                                                            filc_object_flags object_flags)
{
    if (!zero_mode && !(object_flags & FILC_OBJECT_FLAG_MMAP))
        filc_memset_small_word(filc_object_lower(result), 0, size);
    pas_store_store_fence();
    return result;
}

static PAS_ALWAYS_INLINE filc_object* finish_allocate(
    filc_thread* my_thread, pas_allocation_result allocation_result, size_t size, size_t alignment,
    size_t offset_to_payload, filc_object_flags object_flags,
    filc_exit_allowed_mode exit_allowed_mode, filc_finalizer_queue* finalizer_queue)
{
    static const bool verbose = false;
    if (verbose && (object_flags & FILC_OBJECT_FLAG_MMAP)) {
        pas_log("[%d] allocated mmap %p...%p, %s\n",
                getpid(),
                (char*)allocation_result.begin + offset_to_payload,
                (char*)allocation_result.begin + offset_to_payload + size,
                pas_zero_mode_get_string(allocation_result.zero_mode));
        filc_thread_dump_stack(my_thread, pas_log_stream);
    }
    filc_thread_assert_allocation_color(my_thread, (void*)allocation_result.begin);
    filc_object* result = initialize_object_header(
        my_thread, (void*)allocation_result.begin, size, alignment, offset_to_payload, object_flags,
        NULL, finalizer_queue);
    if (PAS_UNLIKELY(size > FILC_MAX_BYTES_BETWEEN_POLLCHECKS) && exit_allowed_mode) {
        return finish_allocate_large(my_thread, result, size, allocation_result.zero_mode,
                                     object_flags);
    }
    return finish_allocate_small(result, size, allocation_result.zero_mode, object_flags);
}

static PAS_ALWAYS_INLINE filc_object* allocate_impl(
    filc_thread* my_thread, size_t size, filc_object_flags object_flags,
    filc_exit_allowed_mode exit_allowed_mode)
{
    static const bool verbose = false;
    
    PAS_TESTING_ASSERT(my_thread == filc_get_my_thread());
    PAS_TESTING_ASSERT(my_thread->state & FILC_THREAD_STATE_ENTERED);
    PAS_TESTING_ASSERT(!(object_flags & FILC_OBJECT_FLAG_MMAP));

    if (verbose) {
        pas_log("Allocating %zu bytes\n", size);
        filc_thread_dump_stack(my_thread, pas_log_stream);
    }

    size_t num_words;
    size_t offset_to_payload;
    size_t total_size;
    filc_prepare_allocate(&size, FILC_WORD_SIZE, &offset_to_payload, &total_size);
    return finish_allocate(
        my_thread, filc_thread_allocate(my_thread, total_size),
        size, FILC_WORD_SIZE, offset_to_payload, object_flags, exit_allowed_mode, NULL);
}

filc_object* filc_allocate(filc_thread* my_thread, size_t size)
{
    return allocate_impl(my_thread, size, 0, filc_exit_allowed);
}

filc_object* filc_allocate_without_exiting(filc_thread* my_thread, size_t size)
{
    return allocate_impl(my_thread, size, 0, filc_exit_not_allowed);
}

static PAS_ALWAYS_INLINE filc_object* allocate_aligned_impl(
    filc_thread* my_thread, size_t size, size_t alignment, filc_object_flags object_flags,
    filc_exit_allowed_mode exit_allowed_mode, filc_finalizer_queue* finalizer_queue)
{
    static const bool verbose = false;
    
    PAS_TESTING_ASSERT(my_thread == filc_get_my_thread());
    PAS_TESTING_ASSERT(my_thread->state & FILC_THREAD_STATE_ENTERED);

    if (verbose) {
        pas_log("Allocating %zu bytes with %zu alignment\n", size, alignment);
        filc_thread_dump_stack(my_thread, pas_log_stream);
    }

    pas_heap* heap;
    if ((object_flags & FILC_OBJECT_FLAG_MMAP)) {
        PAS_ASSERT(!finalizer_queue);
        PAS_TESTING_ASSERT(alignment == pas_real_page_size());
        heap = fugc_destructor_heap;
    } else if (finalizer_queue)
        heap = fugc_finalizer_heap;
    else
        heap = fugc_default_heap;

    alignment = pas_max_uintptr(alignment, FILC_WORD_SIZE);
    size_t num_words;
    size_t offset_to_payload;
    size_t total_size;
    filc_prepare_allocate(&size, alignment, &offset_to_payload, &total_size);
    return finish_allocate(
        my_thread, verse_heap_allocate_with_alignment(heap, total_size, alignment),
        size, alignment, offset_to_payload, object_flags, exit_allowed_mode, finalizer_queue);
}

filc_object* filc_allocate_with_alignment(filc_thread* my_thread, size_t size, size_t alignment)
{
    return allocate_aligned_impl(my_thread, size, alignment, 0, filc_exit_allowed, NULL);
}

filc_object* filc_allocate_with_alignment_without_exiting(filc_thread* my_thread,
                                                          size_t size, size_t alignment)
{
    return allocate_aligned_impl(my_thread, size, alignment, 0, filc_exit_not_allowed, NULL);
}

size_t filc_finalizable_alignment(size_t alignment)
{
    size_t finalizable_alignment = sizeof(filc_object) + sizeof(filc_alignment_header);
    PAS_ASSERT(pas_is_power_of_2(finalizable_alignment));
    return pas_max_uintptr(finalizable_alignment, alignment);
}

filc_object* filc_allocate_finalizable_with_alignment(filc_thread* my_thread,
                                                      size_t size, size_t alignment,
                                                      filc_finalizer_queue* finalizer_queue)
{
    return allocate_aligned_impl(
        my_thread, size, filc_finalizable_alignment(alignment), 0, filc_exit_allowed,
        finalizer_queue);
}

static filc_object* finish_reallocate(
    filc_thread* my_thread, pas_allocation_result allocation_result, filc_object* old_object,
    size_t new_size, size_t alignment, size_t offset_to_payload)
{
    static const bool verbose = false;

    if (verbose)
        pas_log("new_size = %zu\n", new_size);

    filc_thread_assert_allocation_color(my_thread, (void*)allocation_result.begin);
    
    check_object_accessible(old_object);

    size_t old_size = filc_object_size_not_null(old_object);
    char* old_aux_ptr = filc_object_aux_ptr(old_object);

    size_t common_size = pas_min_uintptr(new_size, old_size);
    pas_allocation_result new_aux_ptr_result = pas_allocation_result_create_failure();
    if (old_aux_ptr) {
        new_aux_ptr_result = filc_thread_allocate(my_thread, new_size);
        if (PAS_UNLIKELY(filc_current_marking_state)) {
            /* It's posssible that the allocation of the object observed that we're in black
               allocation mode, but the allocation of the aux didn't, because of how TLCs work. So,
               we need to mark the aux if marking is set, just like allocating the aux in
               filc_object_ensure_aux_ptr_slow. */
            verse_heap_set_is_marked_relaxed((void*)new_aux_ptr_result.begin, true);
        }
    }

    filc_object* result = initialize_object_header(
        my_thread, (void*)allocation_result.begin, new_size, alignment, offset_to_payload, 0,
        (char*)new_aux_ptr_result.begin, NULL);
    if (verbose)
        pas_log("old_object = %p, result = %p\n", old_object, result);
    if (new_size > FILC_MAX_BYTES_BETWEEN_POLLCHECKS) {
        if (new_aux_ptr_result.begin)
            filc_push_allocation_root(my_thread, (void*)new_aux_ptr_result.begin);
        filc_exit_with_allocation_root(my_thread, (void*)allocation_result.begin);
    }
    memcpy(filc_object_lower(result), filc_object_lower(old_object), common_size);
    if (new_size > common_size && !allocation_result.zero_mode)
        pas_zero_memory((char*)filc_object_lower(result) + common_size, new_size - common_size);
    if (new_aux_ptr_result.begin && !new_aux_ptr_result.zero_mode)
        pas_zero_memory((void*)new_aux_ptr_result.begin, new_size);
    if (new_size > FILC_MAX_BYTES_BETWEEN_POLLCHECKS) {
        filc_enter_with_allocation_root(my_thread, (void*)allocation_result.begin);
        if (new_aux_ptr_result.begin)
            filc_pop_allocation_root(my_thread, (void*)new_aux_ptr_result.begin);
        FILC_CHECK(
            !(filc_object_get_flags(old_object) & FILC_OBJECT_FLAG_FREE),
            NULL,
            "source object became free during realloc (object = %s).",
            filc_object_to_new_string(old_object));
    }
    /* FIXME: We could conditionalize this. */
    filc_thread_track_object(my_thread, result);
    /* FIXME: This could be optimized the same way that memmove is. */
    if (new_aux_ptr_result.begin) {
        size_t offset;
        PAS_ASSERT(pas_is_aligned(common_size, sizeof(filc_lower_or_box)));
        for (offset = 0; offset < common_size; offset += sizeof(filc_lower_or_box)) {
            filc_lower_or_box* old_lower_or_box_ptr = (filc_lower_or_box*)(old_aux_ptr + offset);
            filc_lower_or_box* new_lower_or_box_ptr = (filc_lower_or_box*)(new_aux_ptr_result.begin
                                                                           + offset);
            filc_lower_or_box lower_or_box = filc_lower_or_box_load_unfenced(old_lower_or_box_ptr);
            void* lower = filc_lower_or_box_extract_lower(lower_or_box);
            filc_store_barrier(my_thread, filc_object_for_lower(lower));
            filc_lower_or_box_store_unfenced_unbarriered(
                new_lower_or_box_ptr, filc_lower_or_box_create_lower(lower));
            if (PAS_UNLIKELY(filc_pollcheck(my_thread, NULL))) {
                FILC_CHECK(
                    !(filc_object_get_flags(old_object) & FILC_OBJECT_FLAG_FREE),
                    NULL,
                    "source object became free during realloc (object = %s).",
                    filc_object_to_new_string(old_object));
            }
        }
    }

    pas_store_store_fence();
    filc_free(old_object);

    return result;
}

filc_object* filc_reallocate(filc_thread* my_thread, filc_object* object, size_t new_size)
{
    PAS_TESTING_ASSERT(my_thread == filc_get_my_thread());
    PAS_TESTING_ASSERT(my_thread->state & FILC_THREAD_STATE_ENTERED);

    size_t offset_to_payload;
    size_t total_size;
    filc_prepare_allocate(&new_size, FILC_WORD_SIZE, &offset_to_payload, &total_size);
    return finish_reallocate(
        my_thread, filc_thread_allocate(my_thread, total_size),
        object, new_size, FILC_WORD_SIZE, offset_to_payload);
}

filc_object* filc_reallocate_with_alignment(filc_thread* my_thread, filc_object* object,
                                            size_t new_size, size_t alignment)
{
    PAS_TESTING_ASSERT(my_thread == filc_get_my_thread());
    PAS_TESTING_ASSERT(my_thread->state & FILC_THREAD_STATE_ENTERED);

    alignment = pas_max_uintptr(alignment, FILC_WORD_SIZE);
    size_t offset_to_payload;
    size_t total_size;
    filc_prepare_allocate(&new_size, alignment, &offset_to_payload, &total_size);
    return finish_reallocate(
        my_thread, verse_heap_allocate_with_alignment(fugc_default_heap, total_size, alignment),
        object, new_size, alignment, offset_to_payload);
}

static PAS_NO_RETURN PAS_NEVER_INLINE void free_fail(filc_object* object)
{
    filc_safety_panic(NULL,
                      "cannot free already free object %s.",
                      filc_object_to_new_string(object));
}

static PAS_ALWAYS_INLINE void free_impl(filc_object* object)
{
    static const bool verbose = false;
    if (verbose) {
        pas_log("freeing ");
        filc_object_dump(object, pas_log_stream);
        pas_log("\n");
    }
    PAS_TESTING_ASSERT(!filc_object_is_special(object)); /* We could allow freeing special objects
                                                            at some point. */
    PAS_TESTING_ASSERT(!(filc_object_get_flags(object) & FILC_OBJECT_FLAG_GLOBAL));
    object->upper = filc_object_lower_not_null(object);
    for (;;) {
        uintptr_t aux = object->aux;
        if ((filc_aux_get_flags(aux) & FILC_OBJECT_FLAG_FREE))
            free_fail(object);
        /* FIXME: This CAS could be relaxed! */
        if (pas_compare_and_swap_uintptr_weak(
                &object->aux, aux,
                filc_aux_create(filc_aux_get_flags(aux) | FILC_OBJECT_FLAG_FREE,
                                filc_aux_get_ptr(aux))))
            break;
    }
}

void filc_free(filc_object* object)
{
    free_impl(object);
}

filc_object* filc_allocate_thread_local(filc_thread* my_thread, size_t size, size_t alignment)
{
    filc_object* result = filc_allocate_with_alignment(my_thread, size, alignment);
    filc_object_array_push(&my_thread->carrier->thread_locals, result);
    return result;
}

filc_object* filc_allocate_thread_local_with_ptrs(filc_thread* my_thread, size_t size,
                                                  size_t alignment)
{
    filc_object* result = filc_allocate_thread_local(my_thread, size, alignment);
    filc_object_ensure_aux_ptr(my_thread, result);
    return result;
}

static size_t num_ptrtables = 0;

filc_ptr_table* filc_ptr_table_create(filc_thread* my_thread)
{
    filc_ptr_table* result = (filc_ptr_table*)filc_object_special_payload_with_manual_tracking(
        filc_allocate_special(my_thread, sizeof(filc_ptr_table), 1, FILC_SPECIAL_TYPE_PTR_TABLE));

    pas_lock_construct(&result->lock);
    filc_ptr_uintptr_hash_map_construct(&result->encode_map);
    result->free_indices_capacity = 10;
    result->free_indices = (uintptr_t*)bmalloc_allocate(sizeof(uintptr_t) * result->free_indices_capacity);
    result->num_free_indices = 0;
    filc_ptr_table_array* array = filc_ptr_table_array_create(my_thread, 10);
    filc_store_barrier(my_thread, filc_object_for_special_payload(array));
    result->array = array;

    if (PAS_ENABLE_TESTING)
        pas_atomic_exchange_add_uintptr(&num_ptrtables, 1);

    return result;
}

void filc_ptr_table_destruct(filc_ptr_table* ptr_table)
{
    static const bool verbose = false;
    if (verbose)
        pas_log("Destructing ptrtable\n");
    pas_allocation_config allocation_config;
    bmalloc_initialize_allocation_config(&allocation_config);
    filc_ptr_uintptr_hash_map_destruct(&ptr_table->encode_map, &allocation_config);
    bmalloc_deallocate(ptr_table->free_indices);

    if (PAS_ENABLE_TESTING)
        pas_atomic_exchange_add_uintptr(&num_ptrtables, (intptr_t)-1);
}

static uintptr_t ptr_table_encode_holding_lock(
    filc_thread* my_thread, filc_ptr_table* ptr_table, filc_ptr ptr)
{
    pas_allocation_config allocation_config;
    bmalloc_initialize_allocation_config(&allocation_config);

    PAS_ASSERT(ptr_table->array);

    filc_ptr_uintptr_hash_map_add_result add_result =
        filc_ptr_uintptr_hash_map_add(&ptr_table->encode_map, ptr, NULL, &allocation_config);
    if (!add_result.is_new_entry) {
        uintptr_t result = add_result.entry->value;
        PAS_ASSERT(result < ptr_table->array->num_entries);
        PAS_ASSERT(result < ptr_table->array->capacity);
        return (result + FILC_PTR_TABLE_OFFSET) << FILC_PTR_TABLE_SHIFT;
    }

    uintptr_t result;
    if (ptr_table->num_free_indices)
        result = ptr_table->free_indices[--ptr_table->num_free_indices];
    else {
        if (ptr_table->array->num_entries >= ptr_table->array->capacity) {
            PAS_ASSERT(ptr_table->array->num_entries == ptr_table->array->capacity);
            size_t new_capacity = ptr_table->array->capacity << 1;
            PAS_ASSERT(new_capacity > ptr_table->array->capacity);
            filc_ptr_table_array* new_array = filc_ptr_table_array_create(my_thread, new_capacity);

            /* There's some universe where we do this loop exited, but it probably just doesn't matter
               at all. */
            size_t index;
            for (index = ptr_table->array->num_entries; index--;) {
                filc_flight_ptr_store(
                    my_thread, new_array->ptrs + index,
                    filc_flight_ptr_load_with_manual_tracking(ptr_table->array->ptrs + index));
            }

            new_array->num_entries = ptr_table->array->num_entries;
            pas_store_store_fence();
            filc_store_barrier(my_thread, filc_object_for_special_payload(new_array));
            ptr_table->array = new_array;
        }

        PAS_ASSERT(ptr_table->array->num_entries < ptr_table->array->capacity);
        result = ptr_table->array->num_entries++;
    }

    PAS_ASSERT(result < ptr_table->array->num_entries);
    PAS_ASSERT(result < ptr_table->array->capacity);
    filc_flight_ptr_store(my_thread, &add_result.entry->key, ptr);
    add_result.entry->value = result;
    filc_flight_ptr_store(my_thread, ptr_table->array->ptrs + result, ptr);
    return (result + FILC_PTR_TABLE_OFFSET) << FILC_PTR_TABLE_SHIFT;
}

uintptr_t filc_ptr_table_encode(filc_thread* my_thread, filc_ptr_table* ptr_table, filc_ptr ptr)
{
    if (!filc_ptr_ptr(ptr) || !filc_ptr_object(ptr)
        || (filc_object_get_flags(filc_ptr_object(ptr)) & FILC_OBJECT_FLAG_FREE))
        return 0;
    pas_lock_lock(&ptr_table->lock);
    uintptr_t result = ptr_table_encode_holding_lock(my_thread, ptr_table, ptr);
    pas_lock_unlock(&ptr_table->lock);
    return result;
}

filc_ptr filc_ptr_table_decode_with_manual_tracking(filc_ptr_table* ptr_table, uintptr_t encoded_ptr)
{
    filc_ptr_table_array* array = ptr_table->array;
    
    size_t index = (encoded_ptr >> FILC_PTR_TABLE_SHIFT) - FILC_PTR_TABLE_OFFSET;
    if (index >= array->num_entries)
        return filc_ptr_forge_null();

    /* NULL shouldn't have gotten this far. */
    PAS_TESTING_ASSERT(encoded_ptr);

    filc_ptr result = filc_flight_ptr_load_with_manual_tracking(array->ptrs + index);
    if (!filc_ptr_ptr(result))
        return filc_ptr_forge_null();

    PAS_TESTING_ASSERT(filc_ptr_object(result));
    if (filc_object_get_flags(filc_ptr_object(result)) & FILC_OBJECT_FLAG_FREE)
        return filc_ptr_forge_null();

    return result;
}

filc_ptr filc_ptr_table_decode(filc_thread* my_thread, filc_ptr_table* ptr_table,
                               uintptr_t encoded_ptr)
{
    filc_ptr result = filc_ptr_table_decode_with_manual_tracking(ptr_table, encoded_ptr);
    filc_thread_track_object(my_thread, filc_ptr_object(result));
    return result;
}

filc_ptr_table_array* filc_ptr_table_array_create(filc_thread* my_thread, size_t capacity)
{
    size_t array_size;
    PAS_ASSERT(!pas_mul_uintptr_overflow(sizeof(filc_ptr), capacity, &array_size));
    size_t total_size;
    PAS_ASSERT(!pas_add_uintptr_overflow(
                   PAS_OFFSETOF(filc_ptr_table_array, ptrs), array_size, &total_size));
    
    filc_ptr_table_array* result = (filc_ptr_table_array*)
        filc_object_special_payload_with_manual_tracking(
            filc_allocate_special(my_thread, total_size, 1, FILC_SPECIAL_TYPE_PTR_TABLE_ARRAY));
    result->capacity = capacity;

    return result;
}

filc_exact_ptr_table* filc_exact_ptr_table_create(filc_thread* my_thread,
                                                  filc_ref_strength ref_strength)
{
    filc_exact_ptr_table* result = (filc_exact_ptr_table*)
        filc_object_special_payload_with_manual_tracking(
            filc_allocate_special_with_heap(
                my_thread, sizeof(filc_exact_ptr_table), 1, FILC_SPECIAL_TYPE_EXACT_PTR_TABLE,
                ref_strength == filc_strong_ref_strength
                ? fugc_destructor_heap : fugc_census_and_destructor_heap));

    pas_lock_construct(&result->lock);
    result->ref_strength = ref_strength;
    filc_uintptr_ptr_hash_map_construct(&result->decode_map);

    return result;
}

void filc_exact_ptr_table_destruct(filc_exact_ptr_table* ptr_table)
{
    static const bool verbose = false;
    if (verbose)
        pas_log("Destructing exact_ptrtable\n");
    pas_allocation_config allocation_config;
    bmalloc_initialize_allocation_config(&allocation_config);
    filc_uintptr_ptr_hash_map_destruct(&ptr_table->decode_map, &allocation_config);
}

uintptr_t filc_exact_ptr_table_encode(filc_thread* my_thread, filc_exact_ptr_table* ptr_table,
                                      filc_ptr ptr)
{
    static const bool verbose = false;
    
    if (verbose) {
        pas_log("exact ptr table %p (%s) encoding ",
                ptr_table, filc_ref_strength_get_string(ptr_table->ref_strength));
        filc_ptr_dump(ptr, pas_log_stream);
        pas_log("\n");
    }

    if (!filc_ptr_object(ptr)
        || (filc_object_get_flags(filc_ptr_object(ptr)) & FILC_OBJECT_FLAG_FREE))
        return (uintptr_t)filc_ptr_ptr(ptr);

    pas_allocation_config allocation_config;
    bmalloc_initialize_allocation_config(&allocation_config);

    filc_uintptr_ptr_hash_map_entry decode_entry;
    decode_entry.key = (uintptr_t)filc_ptr_ptr(ptr);
    filc_flight_ptr_store(my_thread, &decode_entry.value, ptr);
    
    pas_lock_lock(&ptr_table->lock);
    filc_uintptr_ptr_hash_map_set(&ptr_table->decode_map, decode_entry, NULL, &allocation_config);
    pas_lock_unlock(&ptr_table->lock);
    
    return (uintptr_t)filc_ptr_ptr(ptr);
}

filc_ptr filc_exact_ptr_table_decode_with_manual_tracking(filc_thread* my_thread,
                                                          filc_exact_ptr_table* ptr_table,
                                                          uintptr_t encoded_ptr)
{
    static const bool verbose = false;

    if (verbose) {
        pas_log("exact ptr table %p (%s) decoding %p\n",
                ptr_table, filc_ref_strength_get_string(ptr_table->ref_strength), (void*)encoded_ptr);
    }
    
    if (!ptr_table->decode_map.key_count)
        return filc_ptr_forge_invalid((void*)encoded_ptr);
    pas_lock_lock(&ptr_table->lock);
    filc_uintptr_ptr_hash_map_entry result =
        filc_uintptr_ptr_hash_map_get(&ptr_table->decode_map, encoded_ptr);
    pas_lock_unlock(&ptr_table->lock);

    if (verbose) {
        pas_log("exact ptr table %p (%s) decoding %p, tentatively got ",
                ptr_table, filc_ref_strength_get_string(ptr_table->ref_strength), (void*)encoded_ptr);
        filc_ptr_dump(result.value, pas_log_stream);
        pas_log("\n");
    }
    
    if (filc_ptr_is_totally_null(result.value))
        return filc_ptr_forge_invalid((void*)encoded_ptr);
    PAS_ASSERT((uintptr_t)filc_ptr_ptr(result.value) == encoded_ptr);
    PAS_ASSERT(filc_ptr_object(result.value));
    switch(ptr_table->ref_strength) {
    case filc_strong_ref_strength:
        if ((filc_object_get_flags(filc_ptr_object(result.value)) & FILC_OBJECT_FLAG_FREE))
            result.value = filc_ptr_forge_invalid((void*)encoded_ptr);
        break;
    case filc_weak_ref_strength:
        if (!filc_weak_load_barrier(my_thread, result.value))
            result.value = filc_ptr_forge_invalid((void*)encoded_ptr);
        break;
    default:
        PAS_ASSERT(!"Should not be reached");
        break;
    }

    if (verbose) {
        pas_log("exact ptr table %p (%s) decoding %p, returning ",
                ptr_table, filc_ref_strength_get_string(ptr_table->ref_strength), (void*)encoded_ptr);
        filc_ptr_dump(result.value, pas_log_stream);
        pas_log("\n");
    }

    return result.value;
}

filc_ptr filc_exact_ptr_table_decode(filc_thread* my_thread, filc_exact_ptr_table* ptr_table,
                                     uintptr_t encoded_ptr)
{
    filc_ptr result = filc_exact_ptr_table_decode_with_manual_tracking(
        my_thread, ptr_table, encoded_ptr);
    filc_thread_track_object(my_thread, filc_ptr_object(result));
    return result;
}

void filc_exact_ptr_table_census(filc_exact_ptr_table* ptr_table)
{
    static const bool verbose = false;
    if (verbose)
        pas_log("Censusing exact ptr table at %p.\n", ptr_table);

    PAS_ASSERT(ptr_table->ref_strength == filc_weak_ref_strength);

    pas_lock_lock(&ptr_table->lock);
    
    pas_allocation_config allocation_config;
    bmalloc_initialize_allocation_config(&allocation_config);

    filc_uintptr_ptr_hash_map new_decode_map;
    filc_uintptr_ptr_hash_map_construct(&new_decode_map);
    size_t index;
    for (index = ptr_table->decode_map.table_size; index--;) {
        filc_uintptr_ptr_hash_map_entry entry = ptr_table->decode_map.table[index];
        if (filc_uintptr_ptr_hash_map_entry_is_empty_or_deleted(entry))
            continue;
        if (verbose) {
            pas_log("exact ptr table %p considering ", ptr_table);
            filc_ptr_dump(entry.value, pas_log_stream);
            pas_log("\n");
        }
        if (!filc_object_is_live_for_weak(filc_ptr_object(entry.value), FUGC_MARKER))
            continue;
        if (verbose) {
            pas_log("exact ptr table %p keeping ", ptr_table);
            filc_ptr_dump(entry.value, pas_log_stream);
            pas_log("\n");
        }
        filc_uintptr_ptr_hash_map_add_new(&new_decode_map, entry, NULL, &allocation_config);
    }
    filc_uintptr_ptr_hash_map_destruct(&ptr_table->decode_map, &allocation_config);
    ptr_table->decode_map = new_decode_map;
    
    pas_lock_unlock(&ptr_table->lock);
}

filc_weak* filc_weak_create(filc_thread* my_thread, filc_ptr ptr)
{
    /* FIXME: This should use a dedicated pas_local_allocator in filc_thread. */
    filc_weak* weak = (filc_weak*)
        filc_object_special_payload_with_manual_tracking(
            filc_allocate_special(my_thread, sizeof(filc_weak), 1, FILC_SPECIAL_TYPE_WEAK));
    filc_flight_ptr_store_without_barrier(&weak->ptr, ptr);
    pas_store_store_fence();
    return weak;
}

filc_weak_map* filc_weak_map_create(filc_thread* my_thread)
{
    filc_weak_map* weak_map = (filc_weak_map*)
        filc_object_special_payload_with_manual_tracking(
            filc_allocate_special(
                my_thread, sizeof(filc_weak_map), 1, FILC_SPECIAL_TYPE_WEAK_MAP));
    pas_lock_construct(&weak_map->lock);
    filc_ptr_hash_map_construct(&weak_map->map);
    return weak_map;
}

static void remove_inverse_weak_mapping(filc_object* object, filc_inverse_weak_map_key key)
{
    pas_allocation_config allocation_config;
    bmalloc_initialize_allocation_config(&allocation_config);

    verse_heap_page_header* header = verse_heap_get_page_header((uintptr_t)object);
    PAS_ASSERT(header);

    void** client_data_ptr = verse_heap_page_header_lock_client_data(header);
    PAS_ASSERT(client_data_ptr);

    filc_inverse_weak_map_map* map_map = (filc_inverse_weak_map_map*)*client_data_ptr;
    PAS_ASSERT(map_map);
    filc_inverse_weak_map_map_entry* map_entry = filc_inverse_weak_map_map_find(map_map, object);
    PAS_ASSERT(map_entry);
    filc_inverse_weak_map_delete(&map_entry->value, key, NULL, &allocation_config);
    if (!map_entry->value.key_count) {
        filc_inverse_weak_map_map_delete(map_map, object, NULL, &allocation_config);
        if (!map_map->key_count) {
            filc_inverse_weak_map_map_destroy(map_map);
            *client_data_ptr = NULL;
        }
    }

    verse_heap_page_header_unlock_client_data(header);
}

void filc_weak_map_set(filc_thread* my_thread, filc_weak_map* map, filc_ptr key, filc_ptr value)
{
    /* NOTE: It might be that the compiler is relying on this not exiting, due to how this gets
       called when implementing setjmp.
       
       But it's not clear. Maybe it's called at a valid safepoint. */
    
    filc_store_barrier(my_thread, filc_ptr_object(value));
    
    pas_allocation_config allocation_config;
    bmalloc_initialize_allocation_config(&allocation_config);

    pas_lock_lock(&map->lock);

    if (filc_ptr_is_totally_null(value)) {
        filc_ptr_hash_map_entry entry =
            filc_ptr_hash_map_take(&map->map, key, NULL, &allocation_config);
        if (filc_ptr_is_markable(key) && filc_ptr_is_markable(entry.value)) {
            remove_inverse_weak_mapping(
                filc_ptr_object(key), filc_inverse_weak_map_key_create(map, filc_ptr_ptr(key)));
        }
    } else {
        filc_ptr_hash_map_add_result add_result =
            filc_ptr_hash_map_add(&map->map, key, NULL, &allocation_config);
        if (add_result.is_new_entry) {
            add_result.entry->key = key;
            add_result.entry->value = value;
        } else {
            if (filc_ptr_is_markable(add_result.entry->value) &&
                !filc_ptr_is_markable(value)) {
                remove_inverse_weak_mapping(
                    filc_ptr_object(key), filc_inverse_weak_map_key_create(map, filc_ptr_ptr(key)));
            }
            add_result.entry->value = value;
        }
        if (filc_ptr_is_markable(key) && filc_ptr_is_markable(value)) {
            verse_heap_page_header* header =
                verse_heap_get_page_header((uintptr_t)filc_ptr_object(key));
            PAS_ASSERT(header);

            void** client_data_ptr = verse_heap_page_header_lock_client_data(header);
            PAS_ASSERT(client_data_ptr);

            filc_inverse_weak_map_map* map_map = (filc_inverse_weak_map_map*)*client_data_ptr;
            if (!map_map) {
                map_map = filc_inverse_weak_map_map_create();
                *client_data_ptr = map_map;
            }
            filc_inverse_weak_map_map_add_result add_result =
                filc_inverse_weak_map_map_add(map_map, filc_ptr_object(key),
                                              NULL, &allocation_config);
            if (add_result.is_new_entry) {
                add_result.entry->key = filc_ptr_object(key);
                filc_inverse_weak_map_construct(&add_result.entry->value);
            }
            filc_inverse_weak_map_set(
                &add_result.entry->value,
                filc_inverse_weak_map_entry_create(
                    filc_inverse_weak_map_key_create(map, filc_ptr_ptr(key)),
                    filc_ptr_object(value)),
                NULL, &allocation_config);
            
            for (;;) {
                uintptr_t aux = filc_ptr_object(key)->aux;
                if ((filc_aux_get_flags(aux) & FILC_OBJECT_FLAG_WEAK_KEY))
                    break;
                if (pas_compare_and_swap_uintptr_weak(
                        &filc_ptr_object(key)->aux, aux,
                        filc_aux_create(filc_aux_get_flags(aux) | FILC_OBJECT_FLAG_WEAK_KEY,
                                        filc_aux_get_ptr(aux))))
                    break;
            }

            verse_heap_page_header_unlock_client_data(header);
        }
    }

    pas_lock_unlock(&map->lock);
}

filc_ptr filc_weak_map_get(filc_weak_map* map, filc_ptr key)
{
    if (filc_object_is_free(filc_ptr_object(key)))
        return filc_ptr_forge_null();
    
    pas_lock_lock(&map->lock);
    filc_ptr_hash_map_entry result = filc_ptr_hash_map_get(&map->map, key);
    pas_lock_unlock(&map->lock);

    return result.value;
}

filc_object* filc_weak_map_snapshot(filc_thread* my_thread, filc_weak_map* map)
{
    /* This currently does not exit.
       
       Reasons:
       
       - If we exit while holding the map's lock, then we'd deadlock the GC, since the GC is
         going to want the map's lock. So we'd have to drop the lock to exit. But if we dropped the
         lock, then our iteration of the map would be invalidated.

       - It's so much simpler to write this code if we know that there are no exits. For example, we
         don't have to track pointers or whatever.
       
       FIXME: At some point it'll become a perf problem tha this doesn't exit! */
      
    pas_lock_lock(&map->lock);

    size_t size = filc_mul_size(
        sizeof(void*), filc_mul_size(filc_add_size(map->map.key_count, 1), 2));

    filc_object* result = filc_allocate_without_exiting(my_thread, size);
    filc_object_ensure_aux_ptr_without_exiting(my_thread, result);

    filc_ptr result_ptr = filc_ptr_create_with_object_and_manual_tracking(result);
    size_t offset = 0;
    size_t index;
    for (index = 0; index < map->map.table_size; ++index) {
        filc_ptr_hash_map_entry entry = map->map.table[index];
        if (filc_ptr_hash_map_entry_is_empty_or_deleted(entry))
            continue;
        filc_ptr key = entry.key;
        if (!filc_weak_load_barrier(my_thread, key))
            continue;
        filc_store_ptr(my_thread, result_ptr, offset, key);
        offset = filc_add_size(offset, sizeof(void*));
        filc_store_ptr(my_thread, result_ptr, offset, entry.value);
        offset = filc_add_size(offset, sizeof(void*));
    }
    filc_store_ptr(my_thread, result_ptr, offset, filc_ptr_forge_null());
    offset = filc_add_size(offset, sizeof(void*));
    filc_store_ptr(my_thread, result_ptr, offset, filc_ptr_forge_null());
    
    pas_lock_unlock(&map->lock);
    return result;
}

void filc_weak_map_census(filc_weak_map* map)
{
    pas_lock_lock(&map->lock);

    pas_allocation_config allocation_config;
    bmalloc_initialize_allocation_config(&allocation_config);

    /* FIXME: It would be super cool if we could filter maps without having to rebuild them like this.
       But whatever, it's another future-me problem. */
    filc_ptr_hash_map new_map;
    filc_ptr_hash_map_construct(&new_map);
    
    unsigned index;
    for (index = map->map.table_size; index--;) {
        filc_ptr_hash_map_entry entry = map->map.table[index];
        if (filc_ptr_hash_map_entry_is_empty_or_deleted(entry))
            continue;
        if (filc_object_is_live_for_weak(filc_ptr_object(entry.key), FUGC_MARKER))
            filc_ptr_hash_map_add_new(&new_map, entry, NULL, &allocation_config);
        else if (filc_ptr_is_markable(entry.key) && filc_ptr_is_markable(entry.value)) {
            remove_inverse_weak_mapping(
                filc_ptr_object(entry.key),
                filc_inverse_weak_map_key_create(map, filc_ptr_ptr(entry.key)));
        }
    }

    filc_ptr_hash_map_destruct(&map->map, &allocation_config);
    map->map = new_map;

    pas_lock_unlock(&map->lock);
}

void filc_weak_map_destruct(filc_weak_map* map)
{
    pas_allocation_config allocation_config;
    bmalloc_initialize_allocation_config(&allocation_config);

    unsigned index;
    for (index = map->map.table_size; index--;) {
        filc_ptr_hash_map_entry entry = map->map.table[index];
        if (filc_ptr_hash_map_entry_is_empty_or_deleted(entry))
            continue;
        if (filc_ptr_is_markable(entry.key) && filc_ptr_is_markable(entry.value)) {
            remove_inverse_weak_mapping(
                filc_ptr_object(entry.key),
                filc_inverse_weak_map_key_create(map, filc_ptr_ptr(entry.key)));
        }
    }

    filc_ptr_hash_map_destruct(&map->map, &allocation_config);
}

filc_inverse_weak_map_map* filc_inverse_weak_map_map_create(void)
{
    filc_inverse_weak_map_map* result =
        (filc_inverse_weak_map_map*)bmalloc_allocate(sizeof(filc_inverse_weak_map_map));
    filc_inverse_weak_map_map_construct(result);
    return result;
}

void filc_inverse_weak_map_map_destroy(filc_inverse_weak_map_map* map)
{
    pas_allocation_config allocation_config;
    bmalloc_initialize_allocation_config(&allocation_config);
    filc_inverse_weak_map_map_destruct(map, &allocation_config);
    bmalloc_deallocate(map);
}

filc_finalizer_queue* filc_finalizer_queue_create(filc_thread* my_thread)
{
    filc_finalizer_queue* finalizer_queue = (filc_finalizer_queue*)
        filc_object_special_payload_with_manual_tracking(
            filc_allocate_special(
                my_thread, sizeof(filc_finalizer_queue), 1, FILC_SPECIAL_TYPE_FINALIZER_QUEUE));
    pas_system_mutex_construct(&finalizer_queue->lock);
    pas_system_condition_construct(&finalizer_queue->cond);
    finalizer_queue->head = NULL;
    finalizer_queue->tail = NULL;
    return finalizer_queue;
}

void filc_finalizer_queue_destruct(filc_finalizer_queue* finalizer_queue)
{
    pas_system_mutex_destruct(&finalizer_queue->lock);
    pas_system_condition_destruct(&finalizer_queue->cond);
}

static filc_object* finalizer_queue_try_dequeue(filc_finalizer_queue* finalizer_queue)
{
    filc_object* result = finalizer_queue->head;
    if (result) {
        finalizer_queue->head = filc_object_get_next_revived(result);
        if (!finalizer_queue->head)
            finalizer_queue->tail = NULL;
    }
    return result;
}

filc_object* filc_finalizer_queue_try_dequeue_with_manual_tracking(
    filc_thread* my_thread, filc_finalizer_queue* finalizer_queue)
{
    PAS_UNUSED_PARAM(my_thread);
    pas_system_mutex_lock(&finalizer_queue->lock);
    filc_object* result = finalizer_queue_try_dequeue(finalizer_queue);
    pas_system_mutex_unlock(&finalizer_queue->lock);
    return result;
}

filc_object* filc_finalizer_queue_dequeue_with_manual_tracking(filc_thread* my_thread,
                                                               filc_finalizer_queue* finalizer_queue)
{
    for (;;) {
        if (pas_system_mutex_try_lock(&finalizer_queue->lock)) {
            filc_object* result = finalizer_queue_try_dequeue(finalizer_queue);
            pas_system_mutex_unlock(&finalizer_queue->lock);
            if (result)
                return result;
        }

        filc_exit(my_thread);
        pas_system_mutex_lock(&finalizer_queue->lock);
        if (!finalizer_queue->head)
            pas_system_condition_wait(&finalizer_queue->cond, &finalizer_queue->lock);
        pas_system_mutex_unlock(&finalizer_queue->lock);
        filc_enter(my_thread);
    }
}

filc_ptr filc_native_zgc_alloc(filc_thread* my_thread, size_t size)
{
    return filc_ptr_create_with_object_and_manual_tracking(filc_allocate(my_thread, size));
}

filc_ptr filc_native_zgc_aligned_alloc(filc_thread* my_thread, size_t alignment, size_t size)
{
    if (alignment <= FILC_MINALIGN)
        return filc_native_zgc_alloc(my_thread, size);
    return filc_ptr_create_with_object_and_manual_tracking(
        filc_allocate_with_alignment(my_thread, size, alignment));
}

static PAS_NO_RETURN PAS_NEVER_INLINE void object_for_deallocate_fail(filc_ptr ptr)
{
    FILC_CHECK(
        filc_ptr_object(ptr),
        NULL,
        "cannot free ptr with no object (ptr = %s).",
        filc_ptr_to_new_string(ptr));
    FILC_CHECK(
        !filc_object_is_special(filc_ptr_object(ptr)),
        NULL,
        "cannot free special object %s.",
        filc_ptr_to_new_string(ptr));
    FILC_CHECK(
        !(filc_object_get_flags(filc_ptr_object(ptr)) & FILC_OBJECT_FLAG_GLOBAL),
        NULL,
        "cannot free global object %s.",
        filc_ptr_to_new_string(ptr));
    FILC_CHECK(
        !(filc_object_get_flags(filc_ptr_object(ptr)) & FILC_OBJECT_FLAG_MMAP),
        NULL,
        "cannot free mmap object %s.",
        filc_ptr_to_new_string(ptr));
    FILC_CHECK(
        filc_ptr_ptr(ptr) == filc_ptr_lower(ptr),
        NULL,
        "cannot free ptr with ptr != lower (ptr = %s).",
        filc_ptr_to_new_string(ptr));
    PAS_UNREACHABLE();
}

static PAS_ALWAYS_INLINE filc_object* object_for_deallocate(filc_ptr ptr)
{
    if (!filc_ptr_object(ptr))
        object_for_deallocate_fail(ptr);
    filc_object_flags flags = filc_object_get_flags(filc_ptr_object(ptr));
    if (filc_object_flags_is_special(flags) ||
        (flags & FILC_OBJECT_FLAG_GLOBAL) ||
        (flags & FILC_OBJECT_FLAG_MMAP) ||
        filc_ptr_ptr(ptr) != filc_ptr_lower(ptr))
        object_for_deallocate_fail(ptr);
    return filc_ptr_object(ptr);
}

filc_ptr filc_native_zgc_realloc(filc_thread* my_thread, filc_ptr old_ptr, size_t size)
{
    static const bool verbose = false;
    
    if (!filc_ptr_ptr(old_ptr))
        return filc_native_zgc_alloc(my_thread, size);
    if (verbose)
        pas_log("zrealloc to size = %zu\n", size);
    return filc_ptr_create_with_object_and_manual_tracking(
        filc_reallocate(my_thread, object_for_deallocate(old_ptr), size));
}

filc_ptr filc_native_zgc_aligned_realloc(filc_thread* my_thread,
                                         filc_ptr old_ptr, size_t alignment, size_t size)
{
    if (!filc_ptr_ptr(old_ptr))
        return filc_native_zgc_aligned_alloc(my_thread, alignment, size);
    return filc_ptr_create_with_object_and_manual_tracking(
        filc_reallocate_with_alignment(my_thread, object_for_deallocate(old_ptr), size, alignment));
}

filc_ptr filc_native_zgc_realloc_preserving_alignment(filc_thread* my_thread, filc_ptr old_ptr,
                                                      size_t size)
{
    if (!filc_ptr_ptr(old_ptr))
        return filc_native_zgc_alloc(my_thread, size);
    filc_object* object = object_for_deallocate(old_ptr);
    return filc_ptr_create_with_object_and_manual_tracking(
        filc_reallocate_with_alignment(my_thread, object, size, filc_object_alignment(object)));
}

static PAS_ALWAYS_INLINE void free_with_checks(filc_ptr ptr)
{
    if (!filc_ptr_ptr(ptr))
        return;
    free_impl(object_for_deallocate(ptr));
}

void filc_free_with_checks(filc_ptr ptr)
{
    free_with_checks(ptr);
}

void filc_log_allocate(filc_thread* my_thread, const filc_origin* origin, size_t size,
                       size_t alignment)
{
    PAS_UNUSED_PARAM(my_thread);
    if (alloc_stats_enabled) {
        pas_allocation_config allocation_config;
        bmalloc_initialize_allocation_config(&allocation_config);
        pas_lock_lock(&alloc_stat_lock);
        alloc_stat_total_count++;
        alloc_stat_total_bytes += size;
        alloc_stat_table_add_result add_result = alloc_stat_table_add(
            &alloc_stat_table_instance, origin, NULL, &allocation_config);
        if (add_result.is_new_entry) {
            add_result.entry->origin = origin;
            add_result.entry->count = 0;
            add_result.entry->bytes = 0;
        }
        add_result.entry->count++;
        add_result.entry->bytes += size;
        pas_lock_unlock(&alloc_stat_lock);
        return;
    }
    if (!log_allocations_verbose)
        return;
    pas_log("Allocating %zu bytes ", size);
    if (alignment > 1)
        pas_log("(%zu alignment) ", alignment);
    pas_log("at ");
    filc_origin_dump_self(origin, pas_log_stream);
    pas_log("\n");
}

void filc_native_zgc_free(filc_thread* my_thread, filc_ptr ptr)
{
    PAS_UNUSED_PARAM(my_thread);
    free_with_checks(ptr);
}

filc_ptr filc_native_zgc_finq_new(filc_thread* my_thread)
{
    return filc_ptr_for_special_payload_with_manual_tracking(filc_finalizer_queue_create(my_thread));
}

filc_ptr filc_native_zgc_finq_poll(filc_thread* my_thread, filc_ptr finq_ptr)
{
    filc_check_access_special(finq_ptr, FILC_SPECIAL_TYPE_FINALIZER_QUEUE);
    return filc_ptr_create_with_object_and_manual_tracking(
        filc_finalizer_queue_try_dequeue_with_manual_tracking(
            my_thread, (filc_finalizer_queue*)filc_ptr_ptr(finq_ptr)));
}

filc_ptr filc_native_zgc_finq_wait(filc_thread* my_thread, filc_ptr finq_ptr)
{
    filc_check_access_special(finq_ptr, FILC_SPECIAL_TYPE_FINALIZER_QUEUE);
    return filc_ptr_create_with_object_and_manual_tracking(
        filc_finalizer_queue_dequeue_with_manual_tracking(
            my_thread, (filc_finalizer_queue*)filc_ptr_ptr(finq_ptr)));
}

filc_ptr filc_native_zgc_finq_alloc(filc_thread* my_thread, filc_ptr finq_ptr, size_t size)
{
    filc_check_access_special(finq_ptr, FILC_SPECIAL_TYPE_FINALIZER_QUEUE);
    return filc_ptr_create_with_object_and_manual_tracking(
        filc_allocate_finalizable_with_alignment(
            my_thread, size, 1, (filc_finalizer_queue*)filc_ptr_ptr(finq_ptr)));
}

filc_ptr filc_native_zgc_finq_aligned_alloc(filc_thread* my_thread, filc_ptr finq_ptr,
                                            size_t alignment, size_t size)
{
    filc_check_access_special(finq_ptr, FILC_SPECIAL_TYPE_FINALIZER_QUEUE);
    return filc_ptr_create_with_object_and_manual_tracking(
        filc_allocate_finalizable_with_alignment(
            my_thread, size, alignment, (filc_finalizer_queue*)filc_ptr_ptr(finq_ptr)));
}

filc_ptr filc_native_zgetlower(filc_thread* my_thread, filc_ptr ptr)
{
    PAS_UNUSED_PARAM(my_thread);
    return filc_ptr_with_ptr(ptr, filc_ptr_lower(ptr));
}

filc_ptr filc_native_zgetupper(filc_thread* my_thread, filc_ptr ptr)
{
    PAS_UNUSED_PARAM(my_thread);
    return filc_ptr_with_ptr(ptr, filc_ptr_upper(ptr));
}

bool filc_native_zhasvalidcap(filc_thread* my_thread, filc_ptr ptr)
{
    PAS_UNUSED_PARAM(my_thread);
    return filc_ptr_object(ptr)
        && !(filc_object_get_flags(filc_ptr_object(ptr)) & FILC_OBJECT_FLAG_FREE);
}

filc_ptr filc_native_zptrtable_new(filc_thread* my_thread)
{
    return filc_ptr_for_special_payload_with_manual_tracking(filc_ptr_table_create(my_thread));
}

size_t filc_native_zptrtable_encode(filc_thread* my_thread, filc_ptr table_ptr, filc_ptr ptr)
{
    filc_check_access_special(table_ptr, FILC_SPECIAL_TYPE_PTR_TABLE);
    return filc_ptr_table_encode(my_thread, (filc_ptr_table*)filc_ptr_ptr(table_ptr), ptr);
}

filc_ptr filc_native_zptrtable_decode(filc_thread* my_thread, filc_ptr table_ptr, size_t encoded_ptr)
{
    PAS_UNUSED_PARAM(my_thread);
    filc_check_access_special(table_ptr, FILC_SPECIAL_TYPE_PTR_TABLE);
    return filc_ptr_table_decode_with_manual_tracking(
        (filc_ptr_table*)filc_ptr_ptr(table_ptr), encoded_ptr);
}

filc_ptr filc_native_zexact_ptrtable_new(filc_thread* my_thread)
{
    return filc_ptr_for_special_payload_with_manual_tracking(
        filc_exact_ptr_table_create(my_thread, filc_strong_ref_strength));
}

filc_ptr filc_native_zexact_ptrtable_new_weak(filc_thread* my_thread)
{
    return filc_ptr_for_special_payload_with_manual_tracking(
        filc_exact_ptr_table_create(my_thread, filc_weak_ref_strength));
}

bool filc_native_zexact_ptrtable_is_weak(filc_thread* my_thread, filc_ptr table_ptr)
{
    PAS_UNUSED_PARAM(my_thread);
    filc_check_access_special(table_ptr, FILC_SPECIAL_TYPE_EXACT_PTR_TABLE);
    return ((filc_exact_ptr_table*)filc_ptr_ptr(table_ptr))->ref_strength == filc_weak_ref_strength;
}

size_t filc_native_zexact_ptrtable_encode(filc_thread* my_thread, filc_ptr table_ptr, filc_ptr ptr)
{
    filc_check_access_special(table_ptr, FILC_SPECIAL_TYPE_EXACT_PTR_TABLE);
    return filc_exact_ptr_table_encode(my_thread, (filc_exact_ptr_table*)filc_ptr_ptr(table_ptr), ptr);
}

filc_ptr filc_native_zexact_ptrtable_decode(filc_thread* my_thread, filc_ptr table_ptr,
                                            size_t encoded_ptr)
{
    filc_check_access_special(table_ptr, FILC_SPECIAL_TYPE_EXACT_PTR_TABLE);
    return filc_exact_ptr_table_decode_with_manual_tracking(
        my_thread, (filc_exact_ptr_table*)filc_ptr_ptr(table_ptr), encoded_ptr);
}

filc_ptr filc_native_zweak_new(filc_thread* my_thread, filc_ptr ptr)
{
    return filc_ptr_for_special_payload_with_manual_tracking(filc_weak_create(my_thread, ptr));
}

filc_ptr filc_native_zweak_get(filc_thread* my_thread, filc_ptr weak_ptr)
{
    filc_check_access_special(weak_ptr, FILC_SPECIAL_TYPE_WEAK);
    return filc_weak_get(my_thread, (filc_weak*)filc_ptr_ptr(weak_ptr));
}

filc_ptr filc_native_zweak_map_new(filc_thread* my_thread)
{
    return filc_ptr_for_special_payload_with_manual_tracking(filc_weak_map_create(my_thread));
}

void filc_native_zweak_map_set(filc_thread* my_thread, filc_ptr weak_map_ptr, filc_ptr key_ptr,
                               filc_ptr value_ptr)
{
    filc_check_access_special(weak_map_ptr, FILC_SPECIAL_TYPE_WEAK_MAP);
    filc_weak_map_set(my_thread, (filc_weak_map*)filc_ptr_ptr(weak_map_ptr), key_ptr, value_ptr);
}

filc_ptr filc_native_zweak_map_get(filc_thread* my_thread, filc_ptr weak_map_ptr, filc_ptr key_ptr)
{
    PAS_UNUSED_PARAM(my_thread);
    filc_check_access_special(weak_map_ptr, FILC_SPECIAL_TYPE_WEAK_MAP);
    return filc_weak_map_get((filc_weak_map*)filc_ptr_ptr(weak_map_ptr), key_ptr);
}

size_t filc_native_zweak_map_size(filc_thread* my_thread, filc_ptr weak_map_ptr)
{
    PAS_UNUSED_PARAM(my_thread);
    filc_check_access_special(weak_map_ptr, FILC_SPECIAL_TYPE_WEAK_MAP);
    return ((filc_weak_map*)filc_ptr_ptr(weak_map_ptr))->map.key_count;
}

filc_ptr filc_native_zweak_map_snapshot_impl(filc_thread* my_thread, filc_ptr weak_map_ptr)
{
    PAS_UNUSED_PARAM(my_thread);
    filc_check_access_special(weak_map_ptr, FILC_SPECIAL_TYPE_WEAK_MAP);
    return filc_ptr_create_with_object_and_manual_tracking(
        filc_weak_map_snapshot(my_thread, (filc_weak_map*)filc_ptr_ptr(weak_map_ptr)));
}

size_t filc_native_ztesting_get_num_ptrtables(filc_thread* my_thread)
{
    PAS_UNUSED_PARAM(my_thread);
    return num_ptrtables;
}

void filc_validate_object(filc_object* object, const filc_origin* origin)
{
    if (object == &filc_free_singleton) {
        FILC_ASSERT(!filc_object_size_not_null(object), origin);
        FILC_ASSERT(object->aux == filc_aux_create(FILC_OBJECT_FLAG_FREE |
                                                   FILC_OBJECT_FLAG_GLOBAL |
                                                   FILC_OBJECT_FLAG_READONLY,
                                                   NULL), origin);
        return;
    }

    if (filc_object_is_special(object)) {
        FILC_CHECK(
            !filc_object_size_not_null(object),
            origin,
            "special object has non-null size (object = %s, object at %p, upper = %p)",
            filc_object_to_new_string(object), object, object->upper);
        FILC_ASSERT(filc_special_type_is_valid(filc_object_special_type(object)), origin);
        if (filc_object_special_type(object) != FILC_SPECIAL_TYPE_FUNCTION &&
            filc_object_special_type(object) != FILC_SPECIAL_TYPE_DL_HANDLE) {
            FILC_ASSERT(pas_is_aligned(
                            (uintptr_t)filc_object_special_payload_with_manual_tracking(object),
                            FILC_WORD_SIZE), origin);
            FILC_ASSERT(filc_object_aux_ptr(object)
                        == filc_object_special_payload_with_manual_tracking(object), origin);
        }
        return;
    }

    FILC_ASSERT(pas_is_aligned((uintptr_t)filc_object_lower(object), FILC_WORD_SIZE), origin);
    FILC_ASSERT(pas_is_aligned((uintptr_t)filc_object_upper(object), FILC_WORD_SIZE), origin);
    FILC_ASSERT(filc_object_upper(object) >= filc_object_lower(object), origin);
}

void filc_validate_ptr(filc_ptr ptr, const filc_origin* origin)
{
    if (filc_ptr_is_boxed_int(ptr))
        return;
    
    filc_validate_object(filc_ptr_object(ptr), origin);
}

filc_ptr filc_native_zptr_to_new_string(filc_thread* my_thread, filc_ptr ptr)
{
    char* str = filc_ptr_to_new_string(ptr);
    filc_ptr result = filc_strdup(my_thread, str);
    bmalloc_deallocate(str);
    return result;
}

filc_ptr filc_native_zptr_contents_to_new_string(filc_thread* my_thread, filc_ptr ptr)
{
    char* str = filc_ptr_contents_to_new_string(ptr);
    filc_ptr result = filc_strdup(my_thread, str);
    bmalloc_deallocate(str);
    return result;
}

static const char* fix_ptr_name(const char* ptr_name)
{
    if (!ptr_name)
        return "";
    pas_allocation_config allocation_config;
    bmalloc_initialize_allocation_config(&allocation_config);
    pas_string_stream stream;
    pas_string_stream_construct(&stream, &allocation_config);
    pas_string_stream_printf(&stream, "%s ", ptr_name);
    return pas_string_stream_take_string(&stream);
}

PAS_NEVER_INLINE PAS_NO_RETURN void filc_check_aligned_access_fail(
    filc_ptr ptr, size_t bytes, size_t alignment, filc_access_kind kind, const char* ptr_name)
{
    filc_validate_ptr(ptr, NULL);

    PAS_ASSERT(bytes);

    ptr_name = fix_ptr_name(ptr_name);

    FILC_CHECK(
        pas_is_aligned((uintptr_t)filc_ptr_ptr(ptr), alignment),
        NULL,
        "alignment requirement of %zu bytes not met during %s; in this case %sptr %% %zu = %zu "
        "(%sptr = %s).",
        alignment, filc_access_kind_get_string(kind), ptr_name, alignment,
        (size_t)filc_ptr_ptr(ptr) % alignment, ptr_name, filc_ptr_to_new_string(ptr));

    FILC_CHECK(
        filc_ptr_object(ptr),
        NULL,
        "cannot %s %spointer with null object (%sptr = %s).",
        filc_access_kind_get_string(kind), ptr_name, ptr_name, filc_ptr_to_new_string(ptr));

    FILC_CHECK(
        !(filc_object_get_flags(filc_ptr_object(ptr)) & FILC_OBJECT_FLAG_FREE),
        NULL,
        "cannot %s %spointer to free object (%sptr = %s).",
        filc_access_kind_get_string(kind), ptr_name, ptr_name, filc_ptr_to_new_string(ptr));
    
    FILC_CHECK(
        !(filc_object_get_flags(filc_ptr_object(ptr)) & FILC_OBJECT_FLAGS_SPECIAL_MASK),
        NULL,
        "cannot %s %spointer to special object (%sptr = %s).",
        filc_access_kind_get_string(kind), ptr_name, ptr_name, filc_ptr_to_new_string(ptr));
    
    FILC_CHECK(
        filc_ptr_ptr(ptr) >= filc_ptr_lower(ptr),
        NULL,
        "cannot %s %spointer with ptr < lower (%sptr = %s).", 
        filc_access_kind_get_string(kind), ptr_name, ptr_name, filc_ptr_to_new_string(ptr));

    FILC_CHECK(
        filc_ptr_ptr(ptr) < filc_ptr_upper(ptr),
        NULL,
        "cannot %s %spointer with ptr >= upper (%sptr = %s).",
        filc_access_kind_get_string(kind), ptr_name, ptr_name, filc_ptr_to_new_string(ptr));

    FILC_CHECK(
        bytes <= (uintptr_t)((char*)filc_ptr_upper(ptr) - (char*)filc_ptr_ptr(ptr)),
        NULL,
        "cannot %s %zu bytes when upper - ptr = %zu (%sptr = %s).",
        filc_access_kind_get_string(kind), bytes,
        (size_t)((char*)filc_ptr_upper(ptr) - (char*)filc_ptr_ptr(ptr)),
        ptr_name, filc_ptr_to_new_string(ptr));

    if (kind == filc_write_access) {
        FILC_CHECK(
            !(filc_object_get_flags(filc_ptr_object(ptr)) & FILC_OBJECT_FLAG_READONLY),
            NULL,
            "cannot write to read-only object (%sptr = %s).",
            ptr_name, filc_ptr_to_new_string(ptr));
    }
    
    PAS_UNREACHABLE();
}

filc_panic_context* filc_start_panicking(void)
{
    filc_assert_my_thread_is_entered();

    pas_system_thread_id current_thread = pas_get_current_system_thread_id();
    for (;;) {
        PAS_ASSERT(filc_panicking_thread != current_thread);
        if (pas_system_thread_id_weak_cas(&filc_panicking_thread,
                                          PAS_NULL_SYSTEM_THREAD_ID,
                                          current_thread))
            break;
    }

    filc_panic_context* result = (filc_panic_context*)bmalloc_allocate(sizeof(filc_panic_context));
    pas_allocation_config allocation_config;
    bmalloc_initialize_allocation_config(&allocation_config);
    pas_string_stream_construct(&result->stream, &allocation_config);
    return result;
}

static bool write_fully(int fd, const char* buf, size_t length)
{
    const char* current = buf;
    size_t remaining = length;

    while (remaining) {
        ssize_t result = write(fd, current, remaining);
        if (result < 0) {
            if (errno != EINTR)
                return false;
            continue;
        }

        if (!result) {
            /* Totally weird if write(2) returns false. */
            return false;
        }

        current += result;
        remaining -= result;
    }

    return true;
}

static bool write_stream(int fd, pas_string_stream* stream)
{
    return write_fully(fd,
                       pas_string_stream_get_string(stream),
                       pas_string_stream_get_string_length(stream));
}

static bool write_panic_context(int fd, filc_panic_context* context)
{
    return write_stream(fd, &context->stream);
}

static bool write_str(int fd, const char* string)
{
    return write_fully(fd, string, strlen(string));
}

PAS_NO_RETURN void filc_finish_panicking(filc_panic_context* context, const char* kind_string)
{
    int log_fd;
    if (file_log_fd >= 0)
        log_fd = file_log_fd;
    else
        log_fd = PAS_LOG_DEFAULT_FD;
    
    if (filc_exit_on_panic) {
        if (!filc_quiet_panic) {
            PAS_ASSERT(write_panic_context(log_fd, context));
            pas_log("[%d] filc panic: %s\n", pas_getpid(), kind_string);
        }
        _exit(42);
        PAS_ASSERT(!"Should not be reached");
    }

    if (filc_quiet_panic)
        __builtin_trap();

    char my_path[PATH_MAX];
    ssize_t my_path_length = readlink("/proc/self/exe", my_path, sizeof(my_path) - 1);
    if (my_path_length >= 0) {
        my_path[my_path_length] = 0;
        char* basename = strrchr(my_path, '/');
        if (basename) {
            basename++;
            char maxname[32];
            snprintf(maxname, sizeof(maxname), "%s", basename);
            char buf[100];
            time_t my_time = time(NULL);
            snprintf(buf, sizeof(buf), "/var/filc/panics/%ld-%s-%d",
                     my_time, maxname, pas_getpid());
            int file_fd = open(buf, O_CREAT | O_WRONLY | O_TRUNC, 0644);
            if (file_fd >= 0) {
                pas_allocation_config allocation_config;
                bmalloc_initialize_allocation_config(&allocation_config);
                pas_string_stream stream;
                pas_string_stream_construct(&stream, &allocation_config);
                pas_string_stream_printf(&stream, "pid: %d\n", pas_getpid());
                pas_string_stream_printf(&stream, "executable: %s\n", my_path);
                pas_string_stream_printf(&stream, "time: %ld\n", my_time);
                write_stream(file_fd, &stream);
                write_panic_context(file_fd, context);
                write_str(file_fd, "filc panic: ");
                write_str(file_fd, kind_string);
                write_str(file_fd, "\n");
                close(file_fd);
            }
        }
    }

    PAS_ASSERT(write_panic_context(log_fd, context));
    pas_panic("%s\n", kind_string);
}

PAS_NO_RETURN static void optimized_check_fail_impl(filc_panic_context* panic_context,
                                                    const filc_origin* scheduled_origin,
                                                    const filc_origin*const* semantic_origins)
{
    filc_thread* my_thread = filc_get_my_thread();
    size_t index;
    for (index = 0; semantic_origins[index]; ++index) {
        filc_panic_context_printf(panic_context, "semantic origin:\n");
        filc_origin_dump_all_inline_default(semantic_origins[index],
                                            filc_panic_context_stream(panic_context));
    }
    PAS_ASSERT(my_thread->top_frame);
    if (scheduled_origin) {
        my_thread->top_frame->origin = scheduled_origin;
        filc_panic_context_printf(panic_context, "check scheduled at:\n");
    } else
        filc_panic_context_printf(panic_context, "check scheduled at (uncertain):\n");
    filc_thread_dump_stack(my_thread, filc_panic_context_stream(panic_context));
    filc_finish_panicking(panic_context, "thwarted a futile attempt to violate memory safety.");
}

static const char* optimized_access_text(const filc_optimized_access_check_origin* check_origin)
{
    if (check_origin->size) {
        if (check_origin->needs_write)
            return "write";
        return "read";
    }
    return "access";
}

static PAS_NO_RETURN void finish_optimized_access_check_fail(
    filc_panic_context* panic_context, const filc_optimized_access_check_origin* check_origin)
{
    filc_panic_context_printf(panic_context, "\n");
    filc_panic_context_printf(panic_context, "    expected");
    if (check_origin->size) {
        filc_panic_context_printf(panic_context, " %zu %sbytes",
                                  (size_t)check_origin->size,
                                  check_origin->needs_write ? "writable " : "");
    } else if (check_origin->needs_write)
        filc_panic_context_printf(panic_context, " writable capability");
    else
        filc_panic_context_printf(panic_context, " valid capability");
    PAS_ASSERT(check_origin->alignment >= 1);
    PAS_ASSERT(check_origin->alignment <= FILC_WORD_SIZE);
    PAS_ASSERT(pas_is_power_of_2(check_origin->alignment));
    PAS_ASSERT(check_origin->alignment_offset < check_origin->alignment);
    if (check_origin->alignment > 1) {
        filc_panic_context_printf(panic_context, " with ptr aligned to %zu bytes",
                                  (size_t)check_origin->alignment);
        if (check_origin->alignment_offset) {
            filc_panic_context_printf(panic_context, " at offset %zu",
                                      (size_t)check_origin->alignment_offset);
        }
    }
    filc_panic_context_printf(panic_context, ".\n");
    optimized_check_fail_impl(panic_context,
                              check_origin->scheduled_origin,
                              check_origin->semantic_origins);
}

PAS_NEVER_INLINE PAS_NO_RETURN void filc_optimized_access_check_fail(
    filc_ptr ptr, const filc_optimized_access_check_origin* check_origin)
{
    filc_panic_context* panic_context = filc_start_panicking();
    filc_panic_context_printf(panic_context, "filc safety error: ");
    const char* access_text = optimized_access_text(check_origin);
    if (!filc_ptr_object(ptr)) {
        filc_panic_context_printf(panic_context, "cannot %s pointer with null object.\n",
                                  access_text);
    } else if ((filc_object_get_flags(filc_ptr_object(ptr)) & FILC_OBJECT_FLAG_FREE)) {
        filc_panic_context_printf(panic_context, "cannot %s pointer to free object.\n", access_text);
    } else if ((filc_object_get_flags(filc_ptr_object(ptr)) & FILC_OBJECT_FLAGS_SPECIAL_MASK)) {
        filc_panic_context_printf(panic_context, "cannot %s pointer to special object.\n",
                                  access_text);
    } else if (check_origin->size && filc_ptr_ptr(ptr) < filc_ptr_lower(ptr)) {
        filc_panic_context_printf(panic_context, "cannot %s pointer with ptr < lower.\n",
                                  access_text);
    } else if (check_origin->size && filc_ptr_ptr(ptr) >= filc_ptr_upper(ptr)) {
        filc_panic_context_printf(panic_context, "cannot %s pointer with ptr >= upper.\n",
                                  access_text);
    } else if (check_origin->size > (char*)filc_ptr_upper(ptr) - (char*)filc_ptr_ptr(ptr)) {
        filc_panic_context_printf(panic_context, "cannot %s %zu bytes when upper - ptr = %zu.\n",
                                  access_text,
                                  (size_t)check_origin->size,
                                  (size_t)((char*)filc_ptr_upper(ptr) - (char*)filc_ptr_ptr(ptr)));
    } else if (check_origin->needs_write &&
               (filc_object_get_flags(filc_ptr_object(ptr)) & FILC_OBJECT_FLAG_READONLY))
        filc_panic_context_printf(panic_context, "cannot write to read-only object.\n");
    else if (!pas_is_aligned((uintptr_t)filc_ptr_ptr(ptr) + (uintptr_t)check_origin->alignment_offset,
                             check_origin->alignment))
        filc_panic_context_printf(panic_context, "alignment requirement of %u bytes not met.\n",
                                  (unsigned)check_origin->alignment);
    else
        PAS_ASSERT(!"Should not be reached");
    filc_panic_context_printf(panic_context, "    pointer: ");
    filc_ptr_dump(ptr, filc_panic_context_stream(panic_context));
    finish_optimized_access_check_fail(panic_context, check_origin);
}

static filc_panic_context* start_optimized_alignment_contradiction(void)
{
    filc_panic_context* panic_context = filc_start_panicking();
    filc_panic_context_printf(panic_context, "filc safety error: alignment contradiction.\n");
    filc_panic_context_printf(panic_context, "    pointer: ");
    return panic_context;
}

static PAS_NO_RETURN void finish_optimized_alignment_contradiction(
    filc_panic_context* panic_context,
    const filc_optimized_alignment_contradiction_origin* contradiction_origin)
{
    filc_panic_context_printf(panic_context, "\n");
    filc_panic_context_printf(panic_context, "required alignments:\n");
    /* Gotta have at least two alignments for there to have been a contradiction! */
    PAS_ASSERT(contradiction_origin->alignments[0].alignment);
    PAS_ASSERT(contradiction_origin->alignments[1].alignment);
    size_t index;
    for (index = 0; contradiction_origin->alignments[index].alignment; ++index) {
        filc_panic_context_printf(panic_context,
                                  "    align to %zu at offset %zu.\n",
                                  (size_t)contradiction_origin->alignments[index].alignment,
                                  (size_t)contradiction_origin->alignments[index].alignment_offset);
    }
    optimized_check_fail_impl(panic_context,
                              contradiction_origin->scheduled_origin,
                              contradiction_origin->semantic_origins);
}

PAS_NEVER_INLINE PAS_NO_RETURN void filc_optimized_alignment_contradiction(
    filc_ptr ptr, const filc_optimized_alignment_contradiction_origin* contradiction_origin)
{
    filc_panic_context* panic_context = start_optimized_alignment_contradiction();
    filc_ptr_dump(ptr, filc_panic_context_stream(panic_context));
    finish_optimized_alignment_contradiction(panic_context, contradiction_origin);
}

static void stack_ptr_dump(pas_stream* stream, intptr_t offset, size_t size)
{
    pas_stream_printf(stream, "stack_optimized(offset=%ld,size=%zu)", (long)offset, size);
}

PAS_NEVER_INLINE PAS_NO_RETURN void filc_optimized_stack_access_check_fail(
    intptr_t offset, size_t size,
    const filc_optimized_access_check_origin* check_origin)
{
    filc_panic_context* panic_context = filc_start_panicking();
    filc_panic_context_printf(panic_context, "filc safety error: ");
    const char* access_text = optimized_access_text(check_origin);
    if (check_origin->size && offset < 0) {
        filc_panic_context_printf(panic_context, "cannot %s pointer with ptr < lower.\n",
                                  access_text);
    } else if (check_origin->size && (size_t)offset >= size) {
        filc_panic_context_printf(panic_context, "cannot %s pointer with ptr >= upper.\n",
                                  access_text);
    } else if (check_origin->size > size - (size_t)offset) {
        filc_panic_context_printf(panic_context, "cannot %s %zu bytes when upper - ptr = %zu.\n",
                                  access_text,
                                  (size_t)check_origin->size,
                                  (size_t)(size - (size_t)offset));
    } else if (!pas_is_aligned((uintptr_t)offset + (uintptr_t)check_origin->alignment_offset,
                               check_origin->alignment))
        filc_panic_context_printf(panic_context, "alignment requirement of %u bytes not met.\n",
                                  (unsigned)check_origin->alignment);
    else
        PAS_ASSERT(!"Should not be reached");
    filc_panic_context_printf(panic_context, "    pointer: ");
    stack_ptr_dump(filc_panic_context_stream(panic_context), offset, size);
    finish_optimized_access_check_fail(panic_context, check_origin);
}

PAS_NEVER_INLINE PAS_NO_RETURN void filc_optimized_stack_alignment_contradiction(
    intptr_t offset, size_t size,
    const filc_optimized_alignment_contradiction_origin* contradiction_origin)
{
    filc_panic_context* panic_context = start_optimized_alignment_contradiction();
    stack_ptr_dump(filc_panic_context_stream(panic_context), offset, size);
    finish_optimized_alignment_contradiction(panic_context, contradiction_origin);
}

PAS_NEVER_INLINE PAS_NO_RETURN static void masked_access_check_fail_impl(
    filc_ptr ptr, uint64_t mask, size_t size, filc_access_kind access_kind, const filc_origin* origin)
{
    filc_panic_context* panic_context = filc_start_panicking();
    filc_thread* my_thread = filc_get_my_thread();
    PAS_ASSERT(my_thread->top_frame);
    if (origin)
        my_thread->top_frame->origin = origin;
    filc_panic_context_printf(
        panic_context,
        "filc safety error: masked %s not in bounds (even accounting for the mask).\n",
        filc_access_kind_get_string(access_kind));
    filc_panic_context_printf(panic_context, "    pointer: ");
    filc_ptr_dump(ptr, filc_panic_context_stream(panic_context));
    filc_panic_context_printf(panic_context, "\n");
    filc_panic_context_printf(panic_context, "    mask: 0x%lx\n", mask);
    filc_panic_context_printf(panic_context, "    vector size in bytes: %zu\n", size);
    filc_panic_context_printf(panic_context, "origin:\n");
    filc_thread_dump_stack(my_thread, filc_panic_context_stream(panic_context));
    filc_finish_panicking(panic_context, "thwarted a futile attempt to violate memory safety.");
}

PAS_NEVER_INLINE PAS_NO_RETURN void filc_masked_write_check_fail(
    filc_ptr ptr, uint64_t mask, size_t size, const filc_origin* origin)
{
    masked_access_check_fail_impl(ptr, mask, size, filc_write_access, origin);
}

PAS_NEVER_INLINE PAS_NO_RETURN void filc_masked_read_check_fail(
    filc_ptr ptr, uint64_t mask, size_t size, const filc_origin* origin)
{
    masked_access_check_fail_impl(ptr, mask, size, filc_read_access, origin);
}

PAS_NEVER_INLINE PAS_NO_RETURN static void compress_expand_access_check_fail_impl(
    filc_ptr ptr, uint64_t mask, size_t element_size, size_t vector_size,
    filc_access_kind access_kind, const filc_origin* origin)
{
    filc_panic_context* panic_context = filc_start_panicking();
    filc_thread* my_thread = filc_get_my_thread();
    PAS_ASSERT(my_thread->top_frame);
    if (origin)
        my_thread->top_frame->origin = origin;
    filc_panic_context_printf(
        panic_context,
        "filc safety error: %s not in bounds (even accounting for the mask).\n",
        access_kind == filc_write_access ? "compress store" : "expand load");
    filc_panic_context_printf(panic_context, "    pointer: ");
    filc_ptr_dump(ptr, filc_panic_context_stream(panic_context));
    filc_panic_context_printf(panic_context, "\n");
    filc_panic_context_printf(panic_context, "    mask: 0x%lx (%u bits)\n",
                              mask, (unsigned)__builtin_popcount(mask));
    filc_panic_context_printf(panic_context, "    vector size in bytes: %zu\n", vector_size);
    filc_panic_context_printf(panic_context, "    element size in bytes: %zu\n", element_size);
    filc_panic_context_printf(panic_context, "    access size in bytes: %zu\n",
                              element_size * (size_t)__builtin_popcount(mask));
    
    filc_panic_context_printf(panic_context, "origin:\n");
    filc_thread_dump_stack(my_thread, filc_panic_context_stream(panic_context));
    filc_finish_panicking(panic_context, "thwarted a futile attempt to violate memory safety.");
}

PAS_NEVER_INLINE PAS_NO_RETURN void filc_compress_write_check_fail(
    filc_ptr ptr, uint64_t mask, size_t element_size, size_t vector_size, const filc_origin* origin)
{
    compress_expand_access_check_fail_impl(ptr, mask, element_size, vector_size, filc_write_access,
                                           origin);
}

PAS_NEVER_INLINE PAS_NO_RETURN void filc_expand_read_check_fail(
    filc_ptr ptr, uint64_t mask, size_t element_size, size_t vector_size, const filc_origin* origin)
{
    compress_expand_access_check_fail_impl(ptr, mask, element_size, vector_size, filc_read_access,
                                           origin);
}

void filc_check_function_call(filc_ptr ptr)
{
    filc_check_access_special(ptr, FILC_SPECIAL_TYPE_FUNCTION);
}

PAS_NO_RETURN void filc_check_function_call_fail(filc_ptr ptr)
{
    filc_check_function_call(ptr);
    PAS_UNREACHABLE();
}

PAS_NO_RETURN void filc_comdat_link_fail(const char* name, uint64_t signature)
{
    filc_safety_panic(NULL, "linking comdat function %s with signature %llu failed.",
                      name, (unsigned long long)signature);
}

static void check_closure(filc_object* object, const filc_origin* origin)
{
    FILC_CHECK(
        !(filc_object_get_flags(object) & FILC_OBJECT_FLAG_READONLY),
        origin,
        "object %s is not a closure.",
        filc_object_to_new_string(object));
}

PAS_NO_RETURN void filc_check_closure_fail(void* lower, const filc_origin* origin)
{
    PAS_ASSERT(lower);
    filc_object* object = filc_object_for_lower(lower);
    PAS_ASSERT(filc_object_special_type(object) == FILC_SPECIAL_TYPE_FUNCTION);
    check_closure(object, origin);
    PAS_UNREACHABLE();
}

static void fix_origin(const filc_origin* origin)
{
    filc_thread* my_thread = filc_get_my_thread();
    if (origin && my_thread->top_frame)
        my_thread->top_frame->origin = origin;
}

static void check_mmap(filc_ptr ptr)
{
    filc_object* object = filc_ptr_object(ptr);
    PAS_ASSERT(object); /* To use this function you should have already checked that the ptr is
                           accessible. */
    FILC_CHECK(
        filc_object_get_flags(object) & FILC_OBJECT_FLAG_MMAP,
        NULL,
        "cannot perform this operation on something that was not mmapped (ptr = %s).",
        filc_ptr_to_new_string(ptr));
    FILC_CHECK(
        !(filc_object_get_flags(object) & FILC_OBJECT_FLAG_FREE),
        NULL,
        "cannot perform this operation on a free object (ptr = %s).",
        filc_ptr_to_new_string(ptr));
}

void filc_check_extended_access(filc_ptr ptr, size_t bytes, filc_extended_access_kind kind)
{
    PAS_ASSERT(kind == filc_extended_no_access ||
               kind == filc_extended_read_access ||
               kind == filc_extended_write_access ||
               kind == filc_extended_mmap_access);
    if (kind == filc_extended_no_access)
        return;
    filc_check_access(
        ptr, bytes, kind == filc_extended_read_access ? filc_read_access : filc_write_access);
    if (kind == filc_extended_mmap_access)
        check_mmap(ptr);
}

void filc_memset_with_exit(filc_thread* my_thread, void* ptr, unsigned value, size_t bytes)
{
    if (bytes <= FILC_MAX_BYTES_BETWEEN_POLLCHECKS) {
        filc_memset_small(ptr, value, bytes);
        return;
    }
    filc_exit(my_thread);
    memset(ptr, value, bytes);
    filc_enter(my_thread);
}

void filc_memcpy_with_exit(filc_thread* my_thread, void* dst, const void* src, size_t bytes)
{
    if (bytes <= FILC_MAX_BYTES_BETWEEN_POLLCHECKS) {
        memcpy(dst, src, bytes);
        return;
    }
    filc_exit(my_thread);
    memcpy(dst, src, bytes);
    filc_enter(my_thread);
}

void filc_memmove_with_exit(filc_thread* my_thread, void* dst, const void* src, size_t bytes)
{
    if (bytes <= FILC_MAX_BYTES_BETWEEN_POLLCHECKS) {
        memmove(dst, src, bytes);
        return;
    }
    filc_exit(my_thread);
    memmove(dst, src, bytes);
    filc_enter(my_thread);
}

void filc_low_level_ptr_safe_bzero_with_exit(filc_thread* my_thread, void* raw_ptr, size_t bytes)
{
    if (bytes <= FILC_MAX_BYTES_BETWEEN_POLLCHECKS) {
        filc_low_level_ptr_safe_bzero(raw_ptr, bytes);
        return;
    }
    filc_exit(my_thread);
    filc_low_level_ptr_safe_bzero(raw_ptr, bytes);
    filc_enter(my_thread);
}

PAS_NO_RETURN PAS_NEVER_INLINE static void memset_fail(
    filc_ptr ptr, size_t count, const filc_origin* passed_origin)
{
    static const bool verbose = false;
    char* raw_ptr;

    filc_thread* my_thread = filc_get_my_thread();

    fix_origin(passed_origin);

    FILC_DEFINE_FRAME("memset");
    filc_push_frame(my_thread, frame);

    raw_ptr = (char*)filc_ptr_ptr(ptr);

    if (verbose)
        pas_log("count = %zu\n", count);

    filc_check_access(ptr, count, filc_write_access);
    PAS_UNREACHABLE();
}

PAS_ALWAYS_INLINE static void nuke_aux_entry(char* aux_ptr, size_t offset)
{
    filc_lower_or_box* lower_or_box_ptr = (filc_lower_or_box*)(aux_ptr + offset);
    filc_lower_or_box_store_unfenced_unbarriered(
        lower_or_box_ptr, filc_lower_or_box_create_lower(NULL));
}

PAS_ALWAYS_INLINE static void nuke_aux_range(filc_thread* my_thread, char* aux_ptr,
                                             size_t aligned_start_offset, size_t aligned_end_offset,
                                             filc_size_mode size_mode)
{
    if (size_mode == filc_large_size)
        filc_exit(my_thread);

    size_t offset;
    for (offset = aligned_start_offset; offset < aligned_end_offset; offset += FILC_WORD_SIZE)
        nuke_aux_entry(aux_ptr, offset);
    
    if (size_mode == filc_large_size)
        filc_enter(my_thread);
}

PAS_ALWAYS_INLINE static void memset_impl_specialized(filc_thread* my_thread, filc_ptr ptr,
                                                      unsigned value, size_t count,
                                                      filc_size_mode size_mode,
                                                      const filc_origin* origin)
{
    PAS_TESTING_ASSERT(count);

    char* raw_ptr = (char*)filc_ptr_ptr(ptr);
    filc_object* object = filc_ptr_object(ptr);

    if (!object)
        memset_fail(ptr, count, origin);

    char* lower = (char*)filc_object_lower(object);
    char* upper = (char*)filc_object_upper(object);
    CHECK_BOUNDS_FAST(raw_ptr, lower, upper, count, memset_fail(ptr, count, origin));
    CHECK_WRITE_FAST(object, memset_fail(ptr, count, origin));

    if (size_mode == filc_small_size)
        filc_memset_small(raw_ptr, value, count);
    else
        filc_memset_with_exit(my_thread, raw_ptr, value, count);

    char* aux_ptr = filc_object_aux_ptr(object);
    if (!aux_ptr)
        return;

    size_t start_offset = raw_ptr - lower;
    size_t end_offset = start_offset + count;
    size_t aligned_start_offset = pas_round_down_to_power_of_2(start_offset, FILC_WORD_SIZE);
    size_t aligned_end_offset = pas_round_up_to_power_of_2(end_offset, FILC_WORD_SIZE);
    nuke_aux_range(my_thread, aux_ptr, aligned_start_offset, aligned_end_offset, size_mode);
}

PAS_NEVER_INLINE static void memset_large(filc_thread* my_thread, filc_ptr ptr, unsigned value,
                                          size_t count, const filc_origin* origin)
{
    memset_impl_specialized(my_thread, ptr, value, count, filc_large_size, origin);
}

/* Assumes ptr is tracked by GC. */
PAS_ALWAYS_INLINE static void memset_impl(filc_thread* my_thread, filc_ptr ptr, unsigned value,
                                          size_t count, const filc_origin* origin)
{
    if (!count)
        return;
    
    if (count > FILC_MAX_BYTES_FOR_SMALL_CASE) {
        memset_large(my_thread, ptr, value, count, origin);
        return;
    }

    memset_impl_specialized(my_thread, ptr, value, count, filc_small_size, origin);
}

void filc_memset(filc_thread* my_thread, filc_ptr ptr, unsigned value, size_t count,
                 const filc_origin* origin)
{
    memset_impl(my_thread, ptr, value, count, origin);
}

static PAS_NO_RETURN PAS_NEVER_INLINE void memmove_fail(filc_ptr dst, filc_ptr src, size_t count,
                                                        const filc_origin* passed_origin)
{
    static const bool verbose = false;

    filc_thread* my_thread = filc_get_my_thread();

    if (verbose) {
        pas_log("Doing memmove fail to %s from %s with count %zu\n",
                filc_ptr_to_new_string(dst),
                filc_ptr_to_new_string(src),
                count);
        filc_thread_dump_stack(my_thread, pas_log_stream);
    }

    fix_origin(passed_origin);

    FILC_DEFINE_FRAME("memmove");
    filc_push_frame(my_thread, frame);

    filc_check_access_with_name(dst, count, filc_write_access, "destination");
    filc_check_access_with_name(src, count, filc_read_access, "source");
    PAS_UNREACHABLE();
}

enum memmove_smidgen_part {
    memmove_lower_smidgen,
    memmove_upper_smidgen
};

typedef enum memmove_smidgen_part memmove_smidgen_part;

static PAS_ALWAYS_INLINE void memmove_smidgen(memmove_smidgen_part part, char* dst_aux_ptr,
                                              size_t dst_start_offset, size_t dst_end_offset,
                                              bool has_dst_aux,
                                              filc_word_alignment_mode dst_word_alignment_mode,
                                              filc_word_alignment_mode count_word_alignment_mode)
{
    /* This is hella subtle. has_dst_aux means: did we have a dst_aux at the start of the memmove?
       If we didn't have one at the start, then there's no reason to nuke the smidgen, even if we
       since created one. Simple! */
    if (!has_dst_aux)
        return;
    switch (part) {
    case memmove_lower_smidgen:
        if (dst_word_alignment_mode)
            return;
        if (pas_is_aligned(dst_start_offset, FILC_WORD_SIZE))
            return;
        nuke_aux_entry(dst_aux_ptr, pas_round_down_to_power_of_2(dst_start_offset, FILC_WORD_SIZE));
        return;

    case memmove_upper_smidgen:
        if (dst_word_alignment_mode && count_word_alignment_mode)
            return;
        if (pas_is_aligned(dst_end_offset, FILC_WORD_SIZE))
            return;
        nuke_aux_entry(dst_aux_ptr, pas_round_down_to_power_of_2(dst_end_offset, FILC_WORD_SIZE));
        return;
    }
    PAS_ASSERT(!"Bad part");
}

PAS_ALWAYS_INLINE static void* load_lower_for_memmove(char* src_aux_ptr,
                                                      size_t src_offset,
                                                      filc_memory_kind src_memory_kind)
{
    filc_lower_or_box src_lower_or_box = filc_lower_or_box_load_unfenced(
        (filc_lower_or_box*)(src_aux_ptr + src_offset));
    return src_memory_kind == filc_heap_memory
        ? filc_lower_or_box_extract_lower(src_lower_or_box)
        : filc_lower_or_box_get_lower(src_lower_or_box);
}

PAS_ALWAYS_INLINE static void memmove_aux_loop_body(filc_thread* my_thread,
                                                    char** dst_aux_ptr,
                                                    char* src_aux_ptr,
                                                    size_t dst_start_offset,
                                                    size_t src_start_offset,
                                                    size_t dst_end_offset,
                                                    bool do_barrier,
                                                    bool has_dst_aux,
                                                    filc_object* dst_object,
                                                    filc_object* src_object,
                                                    bool is_up,
                                                    filc_memory_kind dst_memory_kind,
                                                    filc_memory_kind src_memory_kind,
                                                    filc_exit_allowed_mode exit_allowed,
                                                    const filc_origin* passed_origin)
{
    PAS_TESTING_ASSERT(dst_end_offset >= dst_start_offset);
    PAS_TESTING_ASSERT(pas_is_aligned(dst_start_offset, FILC_WORD_SIZE));
    PAS_TESTING_ASSERT(pas_is_aligned(src_start_offset, FILC_WORD_SIZE));
    PAS_TESTING_ASSERT(pas_is_aligned(dst_end_offset, FILC_WORD_SIZE));
    PAS_TESTING_ASSERT(src_aux_ptr);
    PAS_TESTING_ASSERT(pas_is_aligned((uintptr_t)src_aux_ptr, FILC_WORD_SIZE));
    size_t dst_offset;
    size_t src_offset;
    if (is_up) {
        dst_offset = dst_start_offset;
        src_offset = src_start_offset;
    } else {
        dst_offset = dst_end_offset;
        src_offset = src_start_offset + (dst_end_offset - dst_start_offset);
    }
    for (;;) {
        if (is_up) {
            if (dst_offset >= dst_end_offset) {
                PAS_TESTING_ASSERT(dst_offset == dst_end_offset);
                return;
            }
        } else {
            if (dst_offset <= dst_start_offset) {
                PAS_TESTING_ASSERT(dst_offset == dst_start_offset);
                return;
            }
            dst_offset -= FILC_WORD_SIZE;
            src_offset -= FILC_WORD_SIZE;
        }
        void* lower = load_lower_for_memmove(src_aux_ptr, src_offset, src_memory_kind);
        bool do_store = true;
        if (!has_dst_aux && !*dst_aux_ptr) {
            PAS_ASSERT(dst_memory_kind == filc_heap_memory);
            if (lower) {
                *dst_aux_ptr = filc_object_ensure_aux_ptr_with_exit_allowed_mode(
                    my_thread, dst_object, exit_allowed);

                if (exit_allowed) {
                    /* We could have exited so recheck that the objects aren't free. Note that
                       checking the dst_object is optional for memory safety (if it's free then it
                       doesn't matter if we copy dangling pointers into it). */
                    FILC_CHECK(
                        !(filc_object_get_flags(dst_object) & FILC_OBJECT_FLAG_FREE),
                        passed_origin,
                        "destination object became free during memmove (object = %s).",
                        filc_object_to_new_string(dst_object));
                    if (src_memory_kind == filc_heap_memory) {
                        FILC_CHECK(
                            !(filc_object_get_flags(src_object) & FILC_OBJECT_FLAG_FREE),
                            passed_origin,
                            "source object became free during memmove (object = %s).",
                            filc_object_to_new_string(src_object));
                    }
                    /* A GC cycle could have run within the exit window and lower could now be a
                       stale pointer. */
                    lower = load_lower_for_memmove(src_aux_ptr, src_offset, src_memory_kind);
                }
            } else
                do_store = false;
        }
        if (do_store) {
            if (!has_dst_aux) {
                PAS_ASSERT(dst_memory_kind == filc_heap_memory);
                /* FIXME: Could optimize the no-dst-aux case to have two loops; one for before when
                   we create the aux and one for after.
                
                   Then, we could do the same barrier specialization that the other paths use.
                
                   But I suspect that this isn't a sufficiently interesting case to worry about for
                   now, and it would not be a super trivial optimization. */
                filc_store_barrier(my_thread, filc_object_for_lower(lower));
            } else if (do_barrier && lower) {
                PAS_ASSERT(dst_memory_kind == filc_heap_memory);
                barrier_impl(my_thread, filc_object_for_lower_not_null(lower));
            }
            filc_lower_or_box* dst_lower_or_box_ptr = (filc_lower_or_box*)(*dst_aux_ptr + dst_offset);
            filc_lower_or_box_store_unfenced_unbarriered(
                dst_lower_or_box_ptr, filc_lower_or_box_create_lower(lower));
        }
        if (is_up) {
            dst_offset += FILC_WORD_SIZE;
            src_offset += FILC_WORD_SIZE;
        }
    }
}

PAS_ALWAYS_INLINE static void memmove_aux_loop(
    filc_thread* my_thread,
    char* dst_aux_ptr,
    char* src_aux_ptr,
    size_t dst_start_offset,
    size_t src_start_offset,
    size_t dst_end_offset,
    filc_size_mode size_mode,
    bool do_barrier,
    bool has_dst_aux,
    filc_object* dst_object,
    filc_object* src_object,
    bool is_up,
    filc_word_alignment_mode dst_word_alignment_mode,
    filc_word_alignment_mode src_word_alignment_mode,
    filc_word_alignment_mode count_word_alignment_mode,
    filc_memory_kind dst_memory_kind,
    filc_memory_kind src_memory_kind,
    filc_exit_allowed_mode exit_allowed,
    const filc_origin* passed_origin)
{
    if (!dst_word_alignment_mode)
        dst_start_offset = pas_round_up_to_power_of_2(dst_start_offset, FILC_WORD_SIZE);
    if (!src_word_alignment_mode)
        src_start_offset = pas_round_up_to_power_of_2(src_start_offset, FILC_WORD_SIZE);
    if (!dst_word_alignment_mode || !count_word_alignment_mode)
        dst_end_offset = pas_round_down_to_power_of_2(dst_end_offset, FILC_WORD_SIZE);

    if (dst_end_offset <= dst_start_offset)
        return;

    if (size_mode == filc_small_size || !exit_allowed) {
        memmove_aux_loop_body(my_thread, &dst_aux_ptr, src_aux_ptr,
                              dst_start_offset, src_start_offset, dst_end_offset,
                              do_barrier, has_dst_aux, dst_object, src_object, is_up,
                              dst_memory_kind, src_memory_kind, exit_allowed, passed_origin);
        return;
    }
    
    PAS_TESTING_ASSERT(dst_object);
    PAS_TESTING_ASSERT(src_object);
    size_t dst_offset;
    size_t src_offset;
    if (is_up) {
        dst_offset = dst_start_offset;
        src_offset = src_start_offset;
    } else {
        dst_offset = dst_end_offset;
        src_offset = src_start_offset + (dst_end_offset - dst_start_offset);
    }
    for (;;) {
        size_t current_dst_start_offset;
        size_t current_dst_end_offset;
        size_t current_src_start_offset;
        PAS_ASSERT(pas_is_aligned(FILC_MAX_BYTES_BETWEEN_POLLCHECKS, FILC_WORD_SIZE));
        if (is_up) {
            if (dst_offset >= dst_end_offset) {
                PAS_TESTING_ASSERT(dst_offset == dst_end_offset);
                break;
            }
            current_dst_start_offset = dst_offset;
            current_dst_end_offset = pas_min_uintptr(
                dst_offset + FILC_MAX_BYTES_BETWEEN_POLLCHECKS,
                dst_end_offset);
            current_src_start_offset = src_offset;
            dst_offset = current_dst_end_offset;
            src_offset += current_dst_end_offset - current_dst_start_offset;
        } else {
            if (dst_offset <= dst_start_offset) {
                PAS_TESTING_ASSERT(dst_offset == dst_start_offset);
                break;
            }
            size_t step = pas_min_uintptr(FILC_MAX_BYTES_BETWEEN_POLLCHECKS,
                                          dst_offset - dst_start_offset);
            current_dst_end_offset = dst_offset;
            current_dst_start_offset = dst_offset - step;
            current_src_start_offset = src_offset - step;
            dst_offset -= step;
            src_offset -= step;
        }
        PAS_TESTING_ASSERT(pas_is_aligned(current_dst_start_offset, FILC_WORD_SIZE));
        PAS_TESTING_ASSERT(pas_is_aligned(current_dst_end_offset, FILC_WORD_SIZE));
        PAS_TESTING_ASSERT(pas_is_aligned(current_src_start_offset, FILC_WORD_SIZE));
        if (has_dst_aux && PAS_UNLIKELY(filc_current_marking_state)
            && dst_memory_kind == filc_heap_memory) {
            bool do_barrier = true;
            memmove_aux_loop_body(my_thread, &dst_aux_ptr, src_aux_ptr,
                                  current_dst_start_offset, current_src_start_offset,
                                  current_dst_end_offset,
                                  do_barrier, has_dst_aux, dst_object, src_object, is_up,
                                  dst_memory_kind, src_memory_kind, filc_exit_allowed, passed_origin);
        } else {
            bool do_barrier = false;
            memmove_aux_loop_body(my_thread, &dst_aux_ptr, src_aux_ptr,
                                  current_dst_start_offset, current_src_start_offset,
                                  current_dst_end_offset,
                                  do_barrier, has_dst_aux, dst_object, src_object, is_up,
                                  dst_memory_kind, src_memory_kind, filc_exit_allowed, passed_origin);
        }
        if (PAS_UNLIKELY(filc_pollcheck(my_thread, passed_origin))) {
            /* NOTE: The destination object check isn't strictly necessary for memory safety
               since it's no big deal to write to an object that has already been freed, so
               long as the object is rooted. */
            if (dst_memory_kind == filc_heap_memory) {
                FILC_CHECK(
                    !(filc_object_get_flags(dst_object) & FILC_OBJECT_FLAG_FREE),
                    passed_origin,
                    "destination object became free during memmove (object = %s).",
                    filc_object_to_new_string(dst_object));
            }
            if (src_memory_kind == filc_heap_memory) {
                FILC_CHECK(
                    !(filc_object_get_flags(src_object) & FILC_OBJECT_FLAG_FREE),
                    passed_origin,
                    "source object became free during memmove (object = %s).",
                    filc_object_to_new_string(src_object));
            }
        }
    }
}

PAS_ALWAYS_INLINE static void memmove_aux_direction_specialized(
    filc_thread* my_thread,
    char* dst_aux_ptr,
    char* src_aux_ptr,
    size_t dst_start_offset,
    size_t src_start_offset,
    size_t dst_end_offset,
    filc_size_mode size_mode,
    bool do_barrier,
    bool has_dst_aux,
    filc_object* dst_object,
    filc_object* src_object,
    bool is_up,
    filc_word_alignment_mode dst_word_alignment_mode,
    filc_word_alignment_mode src_word_alignment_mode,
    filc_word_alignment_mode count_word_alignment_mode,
    filc_memory_kind dst_memory_kind,
    filc_memory_kind src_memory_kind,
    filc_exit_allowed_mode exit_allowed,
    const filc_origin* passed_origin)
{
    memmove_smidgen(is_up ? memmove_lower_smidgen : memmove_upper_smidgen,
                    dst_aux_ptr, dst_start_offset, dst_end_offset, has_dst_aux,
                    dst_word_alignment_mode, count_word_alignment_mode);

    memmove_aux_loop(my_thread, dst_aux_ptr, src_aux_ptr, dst_start_offset, src_start_offset,
                     dst_end_offset, size_mode, do_barrier, has_dst_aux, dst_object, src_object,
                     is_up, dst_word_alignment_mode, src_word_alignment_mode,
                     count_word_alignment_mode, dst_memory_kind, src_memory_kind, exit_allowed,
                     passed_origin);

    memmove_smidgen(is_up ? memmove_upper_smidgen : memmove_lower_smidgen,
                    dst_aux_ptr, dst_start_offset, dst_end_offset, has_dst_aux,
                    dst_word_alignment_mode, count_word_alignment_mode);
}

PAS_ALWAYS_INLINE static void memmove_aux_barrier_specialized(
    filc_thread* my_thread,
    char* dst_aux_ptr,
    char* src_aux_ptr,
    size_t dst_start_offset,
    size_t src_start_offset,
    size_t dst_end_offset,
    filc_size_mode size_mode,
    bool do_barrier,
    bool has_dst_aux,
    filc_object* dst_object,
    filc_object* src_object,
    filc_word_alignment_mode dst_word_alignment_mode,
    filc_word_alignment_mode src_word_alignment_mode,
    filc_word_alignment_mode count_word_alignment_mode,
    filc_memory_kind dst_memory_kind,
    filc_memory_kind src_memory_kind,
    filc_exit_allowed_mode exit_allowed,
    const filc_origin* passed_origin)
{
    // NOTE: If dst_aux_ptr != src_aux_ptr, then we could use either variant.
    if (dst_aux_ptr + dst_start_offset < src_aux_ptr + src_start_offset || !has_dst_aux
        || dst_memory_kind != src_memory_kind) {
        bool is_up = true;
        memmove_aux_direction_specialized(my_thread, dst_aux_ptr, src_aux_ptr,
                                          dst_start_offset, src_start_offset, dst_end_offset,
                                          size_mode, do_barrier, has_dst_aux, dst_object, src_object,
                                          is_up, dst_word_alignment_mode, src_word_alignment_mode,
                                          count_word_alignment_mode, dst_memory_kind, src_memory_kind,
                                          exit_allowed, passed_origin);
        return;
    }
    bool is_up = false;
    memmove_aux_direction_specialized(my_thread, dst_aux_ptr, src_aux_ptr,
                                      dst_start_offset, src_start_offset, dst_end_offset,
                                      size_mode, do_barrier, has_dst_aux, dst_object, src_object,
                                      is_up, dst_word_alignment_mode, src_word_alignment_mode,
                                      count_word_alignment_mode, dst_memory_kind, src_memory_kind,
                                      exit_allowed, passed_origin);
}

PAS_NEVER_INLINE static void memmove_aux_small_barrier_from_stack(filc_thread* my_thread,
                                                                  char* dst_aux_ptr,
                                                                  char* src_aux_ptr,
                                                                  size_t dst_start_offset,
                                                                  size_t src_start_offset,
                                                                  size_t dst_end_offset)
{
    bool do_barrier = true;
    bool has_dst_aux = true;
    memmove_aux_barrier_specialized(my_thread, dst_aux_ptr, src_aux_ptr,
                                    dst_start_offset, src_start_offset, dst_end_offset,
                                    filc_small_size, do_barrier, has_dst_aux, NULL, NULL,
                                    filc_not_word_aligned, filc_not_word_aligned,
                                    filc_not_word_aligned, filc_heap_memory, filc_stack_memory,
                                    filc_exit_allowed, NULL);
}

PAS_NEVER_INLINE static void memmove_aux_small_barrier_from_heap(filc_thread* my_thread,
                                                                 char* dst_aux_ptr,
                                                                 char* src_aux_ptr,
                                                                 size_t dst_start_offset,
                                                                 size_t src_start_offset,
                                                                 size_t dst_end_offset)
{
    bool do_barrier = true;
    bool has_dst_aux = true;
    memmove_aux_barrier_specialized(my_thread, dst_aux_ptr, src_aux_ptr,
                                    dst_start_offset, src_start_offset, dst_end_offset,
                                    filc_small_size, do_barrier, has_dst_aux, NULL, NULL,
                                    filc_not_word_aligned, filc_not_word_aligned,
                                    filc_not_word_aligned, filc_heap_memory, filc_heap_memory,
                                    filc_exit_allowed, NULL);
}

PAS_NEVER_INLINE static void memmove_aux_small_barrier_from_stack_no_exit(filc_thread* my_thread,
                                                                          char* dst_aux_ptr,
                                                                          char* src_aux_ptr,
                                                                          size_t dst_start_offset,
                                                                          size_t src_start_offset,
                                                                          size_t dst_end_offset)
{
    bool do_barrier = true;
    bool has_dst_aux = true;
    memmove_aux_barrier_specialized(my_thread, dst_aux_ptr, src_aux_ptr,
                                    dst_start_offset, src_start_offset, dst_end_offset,
                                    filc_small_size, do_barrier, has_dst_aux, NULL, NULL,
                                    filc_not_word_aligned, filc_not_word_aligned,
                                    filc_not_word_aligned, filc_heap_memory, filc_stack_memory,
                                    filc_exit_not_allowed, NULL);
}

PAS_NEVER_INLINE static void memmove_aux_small_barrier_from_heap_no_exit(filc_thread* my_thread,
                                                                         char* dst_aux_ptr,
                                                                         char* src_aux_ptr,
                                                                         size_t dst_start_offset,
                                                                         size_t src_start_offset,
                                                                         size_t dst_end_offset)
{
    bool do_barrier = true;
    bool has_dst_aux = true;
    memmove_aux_barrier_specialized(my_thread, dst_aux_ptr, src_aux_ptr,
                                    dst_start_offset, src_start_offset, dst_end_offset,
                                    filc_small_size, do_barrier, has_dst_aux, NULL, NULL,
                                    filc_not_word_aligned, filc_not_word_aligned,
                                    filc_not_word_aligned, filc_heap_memory, filc_heap_memory,
                                    filc_exit_not_allowed, NULL);
}

PAS_NEVER_INLINE static void memmove_aux_small_no_dst_from_stack(filc_thread* my_thread,
                                                                 char* dst_aux_ptr,
                                                                 char* src_aux_ptr,
                                                                 size_t dst_start_offset,
                                                                 size_t src_start_offset,
                                                                 size_t dst_end_offset,
                                                                 filc_object* dst_object,
                                                                 filc_object* src_object,
                                                                 const filc_origin* passed_origin)
{
    bool do_barrier = false;
    bool has_dst_aux = false;
    memmove_aux_barrier_specialized(my_thread, dst_aux_ptr, src_aux_ptr,
                                    dst_start_offset, src_start_offset, dst_end_offset,
                                    filc_small_size, do_barrier, has_dst_aux, dst_object, src_object,
                                    filc_not_word_aligned, filc_not_word_aligned,
                                    filc_not_word_aligned, filc_heap_memory, filc_stack_memory,
                                    filc_exit_allowed, passed_origin);
}

PAS_NEVER_INLINE static void memmove_aux_small_no_dst_from_heap(filc_thread* my_thread,
                                                                char* dst_aux_ptr,
                                                                char* src_aux_ptr,
                                                                size_t dst_start_offset,
                                                                size_t src_start_offset,
                                                                size_t dst_end_offset,
                                                                filc_object* dst_object,
                                                                filc_object* src_object,
                                                                const filc_origin* passed_origin)
{
    bool do_barrier = false;
    bool has_dst_aux = false;
    memmove_aux_barrier_specialized(my_thread, dst_aux_ptr, src_aux_ptr,
                                    dst_start_offset, src_start_offset, dst_end_offset,
                                    filc_small_size, do_barrier, has_dst_aux, dst_object, src_object,
                                    filc_not_word_aligned, filc_not_word_aligned,
                                    filc_not_word_aligned, filc_heap_memory, filc_heap_memory,
                                    filc_exit_allowed, passed_origin);
}

PAS_NEVER_INLINE static void memmove_aux_small_no_dst_from_stack_no_exit(
    filc_thread* my_thread,
    char* dst_aux_ptr,
    char* src_aux_ptr,
    size_t dst_start_offset,
    size_t src_start_offset,
    size_t dst_end_offset,
    filc_object* dst_object,
    filc_object* src_object,
    const filc_origin* passed_origin)
{
    bool do_barrier = false;
    bool has_dst_aux = false;
    memmove_aux_barrier_specialized(my_thread, dst_aux_ptr, src_aux_ptr,
                                    dst_start_offset, src_start_offset, dst_end_offset,
                                    filc_small_size, do_barrier, has_dst_aux, dst_object, src_object,
                                    filc_not_word_aligned, filc_not_word_aligned,
                                    filc_not_word_aligned, filc_heap_memory, filc_stack_memory,
                                    filc_exit_not_allowed, passed_origin);
}

PAS_NEVER_INLINE static void memmove_aux_small_no_dst_from_heap_no_exit(
    filc_thread* my_thread,
    char* dst_aux_ptr,
    char* src_aux_ptr,
    size_t dst_start_offset,
    size_t src_start_offset,
    size_t dst_end_offset,
    filc_object* dst_object,
    filc_object* src_object,
    const filc_origin* passed_origin)
{
    bool do_barrier = false;
    bool has_dst_aux = false;
    memmove_aux_barrier_specialized(my_thread, dst_aux_ptr, src_aux_ptr,
                                    dst_start_offset, src_start_offset, dst_end_offset,
                                    filc_small_size, do_barrier, has_dst_aux, dst_object, src_object,
                                    filc_not_word_aligned, filc_not_word_aligned,
                                    filc_not_word_aligned, filc_heap_memory, filc_heap_memory,
                                    filc_exit_not_allowed, passed_origin);
}

PAS_NEVER_INLINE static void memmove_aux_large_no_dst_from_stack(
    filc_thread* my_thread,
    char* dst_aux_ptr,
    char* src_aux_ptr,
    size_t dst_start_offset,
    size_t src_start_offset,
    size_t dst_end_offset,
    filc_object* dst_object,
    filc_object* src_object,
    const filc_origin* passed_origin)
{
    bool do_barrier = false;
    bool has_dst_aux = false;
    memmove_aux_barrier_specialized(my_thread, dst_aux_ptr, src_aux_ptr,
                                    dst_start_offset, src_start_offset, dst_end_offset,
                                    filc_large_size, do_barrier, has_dst_aux, dst_object, src_object,
                                    filc_not_word_aligned, filc_not_word_aligned,
                                    filc_not_word_aligned, filc_heap_memory, filc_stack_memory,
                                    filc_exit_allowed, passed_origin);
}

PAS_NEVER_INLINE static void memmove_aux_large_no_dst_from_heap(filc_thread* my_thread,
                                                                char* dst_aux_ptr,
                                                                char* src_aux_ptr,
                                                                size_t dst_start_offset,
                                                                size_t src_start_offset,
                                                                size_t dst_end_offset,
                                                                filc_object* dst_object,
                                                                filc_object* src_object,
                                                                const filc_origin* passed_origin)
{
    bool do_barrier = false;
    bool has_dst_aux = false;
    memmove_aux_barrier_specialized(my_thread, dst_aux_ptr, src_aux_ptr,
                                    dst_start_offset, src_start_offset, dst_end_offset,
                                    filc_large_size, do_barrier, has_dst_aux, dst_object, src_object,
                                    filc_not_word_aligned, filc_not_word_aligned,
                                    filc_not_word_aligned, filc_heap_memory, filc_heap_memory,
                                    filc_exit_allowed, passed_origin);
}

PAS_ALWAYS_INLINE static void memmove_aux_with_ptrs(
    filc_thread* my_thread,
    char* dst_aux_ptr,
    char* src_aux_ptr,
    size_t dst_start_offset,
    size_t src_start_offset,
    size_t dst_end_offset,
    filc_object* dst_object,
    filc_object* src_object,
    filc_size_mode size_mode,
    filc_word_alignment_mode dst_word_alignment_mode,
    filc_word_alignment_mode src_word_alignment_mode,
    filc_word_alignment_mode count_word_alignment_mode,
    filc_memory_kind dst_memory_kind,
    filc_memory_kind src_memory_kind,
    filc_exit_allowed_mode exit_allowed,
    const filc_origin* origin)
{
    static const bool verbose = false;
    if (verbose)
        pas_log("filc memmove %zu bytes\n", dst_end_offset - dst_start_offset);
    if (dst_aux_ptr) {
        if (!src_aux_ptr ||
            (dst_word_alignment_mode ? 0
             : pas_modulo_power_of_2((uintptr_t)dst_start_offset, FILC_WORD_SIZE)) !=
            (src_word_alignment_mode ? 0
             : pas_modulo_power_of_2((uintptr_t)src_start_offset, FILC_WORD_SIZE))) {
            nuke_aux_range(my_thread, dst_aux_ptr,
                           dst_word_alignment_mode ? dst_start_offset
                           : pas_round_down_to_power_of_2(dst_start_offset, FILC_WORD_SIZE),
                           (dst_word_alignment_mode && count_word_alignment_mode) ? dst_end_offset
                           : pas_round_up_to_power_of_2(dst_end_offset, FILC_WORD_SIZE),
                           size_mode);
            return;
        }
        if ((size_mode == filc_large_size && exit_allowed) || PAS_LIKELY(!filc_current_marking_state)
            || dst_memory_kind == filc_stack_memory) {
            /* NOTE: do_barrier is ignored if we're in large_size and exit is allowed. */
            bool do_barrier = false;
            bool has_dst_aux = true;
            memmove_aux_barrier_specialized(my_thread, dst_aux_ptr, src_aux_ptr,
                                            dst_start_offset, src_start_offset, dst_end_offset,
                                            size_mode, do_barrier, has_dst_aux, dst_object,
                                            src_object, dst_word_alignment_mode,
                                            src_word_alignment_mode, count_word_alignment_mode,
                                            dst_memory_kind, src_memory_kind, exit_allowed, origin);
            return;
        }
        PAS_ASSERT(dst_memory_kind == filc_heap_memory);
        if (src_memory_kind == filc_heap_memory) {
            if (exit_allowed) {
                memmove_aux_small_barrier_from_heap(my_thread, dst_aux_ptr, src_aux_ptr,
                                                    dst_start_offset, src_start_offset,
                                                    dst_end_offset);
            } else {
                memmove_aux_small_barrier_from_heap_no_exit(my_thread, dst_aux_ptr, src_aux_ptr,
                                                            dst_start_offset, src_start_offset,
                                                            dst_end_offset);
            }
        } else {
            if (exit_allowed) {
                memmove_aux_small_barrier_from_stack(my_thread, dst_aux_ptr, src_aux_ptr,
                                                     dst_start_offset, src_start_offset,
                                                     dst_end_offset);
            } else {
                memmove_aux_small_barrier_from_stack_no_exit(my_thread, dst_aux_ptr, src_aux_ptr,
                                                             dst_start_offset, src_start_offset,
                                                             dst_end_offset);
            }
        }
        return;
    }
    PAS_ASSERT(dst_memory_kind == filc_heap_memory);
    if (src_aux_ptr &&
        (dst_word_alignment_mode ? 0
         : pas_modulo_power_of_2((uintptr_t)dst_start_offset, FILC_WORD_SIZE)) ==
        (src_word_alignment_mode ? 0
         : pas_modulo_power_of_2((uintptr_t)src_start_offset, FILC_WORD_SIZE))) {
        if (size_mode == filc_small_size || !exit_allowed) {
            if (src_memory_kind == filc_heap_memory) {
                if (exit_allowed) {
                    memmove_aux_small_no_dst_from_heap(my_thread, dst_aux_ptr, src_aux_ptr,
                                                       dst_start_offset, src_start_offset,
                                                       dst_end_offset, dst_object, src_object,
                                                       origin);
                } else {
                    memmove_aux_small_no_dst_from_heap_no_exit(my_thread, dst_aux_ptr, src_aux_ptr,
                                                               dst_start_offset, src_start_offset,
                                                               dst_end_offset, dst_object, src_object,
                                                               origin);
                }
            } else {
                if (exit_allowed) {
                    memmove_aux_small_no_dst_from_stack(my_thread, dst_aux_ptr, src_aux_ptr,
                                                        dst_start_offset, src_start_offset,
                                                        dst_end_offset, dst_object, src_object,
                                                        origin);
                } else {
                    memmove_aux_small_no_dst_from_stack_no_exit(my_thread, dst_aux_ptr, src_aux_ptr,
                                                                dst_start_offset, src_start_offset,
                                                                dst_end_offset, dst_object,
                                                                src_object, origin);
                }
            }
            return;
        }
        PAS_ASSERT(size_mode == filc_large_size);
        PAS_ASSERT(exit_allowed);
        if (src_memory_kind == filc_heap_memory) {
            memmove_aux_large_no_dst_from_heap(my_thread, dst_aux_ptr, src_aux_ptr,
                                               dst_start_offset, src_start_offset, dst_end_offset,
                                               dst_object, src_object, origin);
        } else {
            memmove_aux_large_no_dst_from_stack(my_thread, dst_aux_ptr, src_aux_ptr,
                                                dst_start_offset, src_start_offset,
                                                dst_end_offset, dst_object, src_object, origin);
        }
    }
}

/* Assumes that the dst/src are tracked by GC. Assumes that count is nonzero. */
PAS_ALWAYS_INLINE static void memmove_size_specialized(
    filc_thread* my_thread, filc_ptr dst,
    filc_ptr src, size_t count,
    filc_size_mode size_mode,
    filc_word_alignment_mode dst_word_alignment_mode,
    filc_word_alignment_mode src_word_alignment_mode,
    filc_word_alignment_mode count_word_alignment_mode,
    filc_exit_allowed_mode exit_allowed,
    const filc_origin* origin)
{
    static const bool verbose = false;

    if (verbose) {
        pas_log("Doing memmove to ");
        filc_ptr_dump(dst, pas_log_stream);
        pas_log(" from ");
        filc_ptr_dump(src, pas_log_stream);
        pas_log(" with count %zu\n", count);
    }

    PAS_TESTING_ASSERT(count);

    filc_object* dst_object = filc_ptr_object_not_null(dst);
    filc_object* src_object = filc_ptr_object_not_null(src);

    PAS_TESTING_ASSERT(dst_object);
    PAS_TESTING_ASSERT(src_object);

    char* dst_start = (char*)filc_ptr_ptr(dst);
    char* src_start = (char*)filc_ptr_ptr(src);

    char* dst_lower = (char*)filc_object_lower(dst_object);
    char* src_lower = (char*)filc_object_lower(src_object);

    if (PAS_ENABLE_TESTING) {
        char* dst_upper = (char*)filc_object_upper(dst_object);
        char* src_upper = (char*)filc_object_upper(src_object);

        /* NOTE: It's tempting to want to assert that we're in bounds. But we cannot! It's possible
           that we stop being in bounds at any time due to an asynchronous free! And in that case it's
           still safe to finish the memcpy, it just means reporting the UAF later or not at all while
           wasting time on a memcpy to memory that will be (but hasn't yet been!) collected. */

        if (dst_word_alignment_mode)
            PAS_ASSERT(pas_is_aligned((uintptr_t)dst_start, FILC_WORD_SIZE));
        if (src_word_alignment_mode)
            PAS_ASSERT(pas_is_aligned((uintptr_t)src_start, FILC_WORD_SIZE));
        if (count_word_alignment_mode)
            PAS_ASSERT(pas_is_aligned(count, FILC_WORD_SIZE));
    }

    if (size_mode == filc_small_size) {
        if (count_word_alignment_mode)
            filc_memmove_small_word(dst_start, src_start, count);
        else
            filc_memmove_small(dst_start, src_start, count);
    } else if (!exit_allowed)
        memmove(dst_start, src_start, count);
    else {
        filc_memmove_with_exit(my_thread, dst_start, src_start, count);
        CHECK_ACCESSIBLE_FAST(src_object, memmove_fail(dst, src, count, origin));
        CHECK_ACCESSIBLE_FAST(dst_object, memmove_fail(dst, src, count, origin));
    }

    /* Here are the cases in descending order of nastiness:
       
       - Target doesn't have an aux, but the source does, and the offsets are in phase. In that case,
         we have to scan through the source aux until we find a non-NULL lower, and then allocate the
         target aux. Allocating the aux might exit, so the barrier state might change.

       - We have to barrier, both have aux, and the offsets are in phase.

       - We don't have to barrier, both have aux, and the offsets are in phase.

       - The destination has aux, but either the source doesn't or the offsets are out of phase.
         Doesn't matter if we have a barrier in this case. We just nuke the dst aux range.

       - Neither has aux. Or, source has aux, the destination does not, but the offsets are out of
         phase. Then there's just nothing to do. Best case ever! */
    char* dst_aux_ptr = filc_object_aux_ptr(dst_object);
    char* src_aux_ptr = filc_object_aux_ptr(src_object);
    size_t dst_start_offset = dst_start - dst_lower;
    size_t src_start_offset = src_start - src_lower;
    size_t dst_end_offset = dst_start_offset + count;
    memmove_aux_with_ptrs(my_thread, dst_aux_ptr, src_aux_ptr, dst_start_offset, src_start_offset,
                          dst_end_offset, dst_object, src_object, size_mode, dst_word_alignment_mode,
                          src_word_alignment_mode, count_word_alignment_mode, filc_heap_memory,
                          filc_heap_memory, exit_allowed, origin);
}

static PAS_NEVER_INLINE void memmove_large(filc_thread* my_thread, filc_ptr dst, filc_ptr src,
                                           size_t count, const filc_origin* origin)
{
    memmove_size_specialized(my_thread, dst, src, count, filc_large_size,
                             filc_not_word_aligned, filc_not_word_aligned,
                             filc_not_word_aligned, filc_exit_allowed, origin);
}

static PAS_NEVER_INLINE void memmove_large_no_exit(filc_thread* my_thread, filc_ptr dst, filc_ptr src,
                                                   size_t count, const filc_origin* origin)
{
    memmove_size_specialized(my_thread, dst, src, count, filc_large_size,
                             filc_not_word_aligned, filc_not_word_aligned,
                             filc_not_word_aligned, filc_exit_not_allowed, origin);
}

static PAS_ALWAYS_INLINE void memmove_already_checked(
    filc_thread* my_thread, filc_ptr dst,
    filc_ptr src, size_t count,
    filc_word_alignment_mode dst_word_alignment_mode,
    filc_word_alignment_mode src_word_alignment_mode,
    filc_word_alignment_mode count_word_alignment_mode,
    filc_exit_allowed_mode exit_allowed,
    const filc_origin* origin)
{
    if (PAS_LIKELY(count < FILC_MAX_BYTES_BETWEEN_POLLCHECKS)) {
        memmove_size_specialized(my_thread, dst, src, count, filc_small_size,
                                 dst_word_alignment_mode, src_word_alignment_mode,
                                 count_word_alignment_mode, exit_allowed, origin);
    } else if (exit_allowed)
        memmove_large(my_thread, dst, src, count, origin);
    else
        memmove_large_no_exit(my_thread, dst, src, count, origin);
}

static PAS_ALWAYS_INLINE void memmove_impl(filc_thread* my_thread, filc_ptr dst, filc_ptr src,
                                           size_t count, filc_exit_allowed_mode exit_allowed,
                                           const filc_origin* origin)
{
    if (!count)
        return;
    
    filc_object* dst_object = filc_ptr_object(dst);
    filc_object* src_object = filc_ptr_object(src);

    if (!dst_object || !src_object)
        memmove_fail(dst, src, count, origin);

    char* dst_start = (char*)filc_ptr_ptr(dst);
    char* src_start = (char*)filc_ptr_ptr(src);

    char* dst_lower = (char*)filc_object_lower(dst_object);
    char* dst_upper = (char*)filc_object_upper(dst_object);
    char* src_lower = (char*)filc_object_lower(src_object);
    char* src_upper = (char*)filc_object_upper(src_object);

    CHECK_BOUNDS_FAST(dst_start, dst_lower, dst_upper, count, memmove_fail(dst, src, count, origin));
    CHECK_BOUNDS_FAST(src_start, src_lower, src_upper, count, memmove_fail(dst, src, count, origin));
    CHECK_WRITE_FAST(dst_object, memmove_fail(dst, src, count, origin));

    memmove_already_checked(my_thread, dst, src, count, filc_not_word_aligned, filc_not_word_aligned,
                            filc_not_word_aligned, exit_allowed, origin);
}

void filc_memmove(filc_thread* my_thread, filc_ptr dst, filc_ptr src, size_t count,
                  const filc_origin* passed_origin)
{
    static const bool verbose = false;
    if (verbose) {
        pas_log("filc_memmove: dst = ");
        filc_ptr_dump(dst, pas_log_stream);
        pas_log(", src = ");
        filc_ptr_dump(src, pas_log_stream);
        pas_log(", count = %zu, origin = ", count);
        filc_origin_dump_all_inline(passed_origin, "/", pas_log_stream);
        pas_log("\n");
    }
    memmove_impl(my_thread, dst, src, count, filc_exit_allowed, passed_origin);
}

void filc_memmove_already_checked(filc_thread* my_thread, filc_ptr dst, filc_ptr src, size_t count,
                                  const filc_origin* passed_origin)
{
    memmove_already_checked(my_thread, dst, src, count, filc_not_word_aligned, filc_not_word_aligned,
                            filc_not_word_aligned, filc_exit_allowed, passed_origin);
}

void filc_memmove_already_checked_aligned(filc_thread* my_thread, filc_ptr dst, filc_ptr src,
                                          size_t count, const filc_origin* passed_origin)
{
    memmove_already_checked(my_thread, dst, src, count, filc_word_aligned, filc_word_aligned,
                            filc_word_aligned, filc_exit_allowed, passed_origin);
}

void filc_memmove_already_checked_small(filc_thread* my_thread, filc_ptr dst, filc_ptr src,
                                        size_t count, const filc_origin* passed_origin)
{
    memmove_size_specialized(my_thread, dst, src, count, filc_small_size,
                             filc_not_word_aligned, filc_not_word_aligned,
                             filc_not_word_aligned, filc_exit_allowed, passed_origin);
}

void filc_memmove_already_checked_small_aligned(filc_thread* my_thread, filc_ptr dst, filc_ptr src,
                                                size_t count, const filc_origin* passed_origin)
{
    memmove_size_specialized(my_thread, dst, src, count, filc_small_size,
                             filc_word_aligned, filc_word_aligned,
                             filc_word_aligned, filc_exit_allowed, passed_origin);
}

static PAS_ALWAYS_INLINE filc_aux_base_and_ptr finish_memmove_small(filc_thread* my_thread,
                                                                    filc_ptr dst, size_t n,
                                                                    void** lowers)
{
    static const bool verbose = false;
    
    size_t index;

    if (verbose) {
        pas_log("doing finish_memmove_small on ");
        filc_ptr_dump(dst, pas_log_stream);
        pas_log(" with lowers: ");
        for (index = 0; index < n; ++index) {
            if (index)
                pas_log(", ");
            pas_log("%p", lowers[index]);
        }
        pas_log("\n");
    }

    char* dst_aux = filc_object_aux_ptr(filc_ptr_object(dst));
    if (!dst_aux) {
        size_t size = filc_object_size(filc_ptr_object(dst));
        if (size <= FILC_MAX_BYTES_BETWEEN_POLLCHECKS) {
            dst_aux = ensure_aux_ptr_slow_size_specialized(
                my_thread, filc_ptr_object(dst), filc_exit_not_allowed, size, filc_small_size);
        } else {
            filc_native_frame native_frame;
            filc_push_native_frame(my_thread, &native_frame);
            for (index = n; index--;)
                filc_native_frame_add(&native_frame, filc_object_for_lower(lowers[index]));
            dst_aux = ensure_aux_ptr_slow_size_specialized(
                my_thread, filc_ptr_object(dst), filc_exit_allowed, size, filc_large_size);
            filc_pop_native_frame(my_thread, &native_frame);
        }
    }
    
    if (filc_current_marking_state) {
        for (index = n; index--;) {
            void* lower = lowers[index];
            if (lower)
                barrier_impl(my_thread, filc_object_for_lower_not_null(lower));
        }
    }

    filc_lower_or_box* dst_base = (filc_lower_or_box*)(
        dst_aux + pas_round_down_to_power_of_2(filc_ptr_offset(dst), FILC_WORD_SIZE));
    for (index = n; index--;) {
        void* lower = lowers[index];
        filc_lower_or_box_store_unfenced_unbarriered(
            dst_base + index, filc_lower_or_box_create_lower(lower));
    }

    filc_aux_base_and_ptr result;
    result.aux_base = dst_aux;
    result.aux_ptr = (char*)dst_base;
    return result;
}

filc_aux_base_and_ptr filc_finish_memmove_small_1(filc_thread* my_thread, filc_ptr dst, void* lower)
{
    return finish_memmove_small(my_thread, dst, 1, &lower);
}

filc_aux_base_and_ptr filc_finish_memmove_small_2(filc_thread* my_thread, filc_ptr dst, void* lower1,
                                                  void* lower2)
{
    void* lowers[2];
    lowers[0] = lower1;
    lowers[1] = lower2;
    return finish_memmove_small(my_thread, dst, 2, lowers);
}

filc_aux_base_and_ptr filc_finish_memmove_small_3(filc_thread* my_thread, filc_ptr dst, void* lower1,
                                                  void* lower2, void* lower3)
{
    void* lowers[3];
    lowers[0] = lower1;
    lowers[1] = lower2;
    lowers[2] = lower3;
    return finish_memmove_small(my_thread, dst, 3, lowers);
}

filc_aux_base_and_ptr filc_finish_memmove_small_4(filc_thread* my_thread, filc_ptr dst, void* lower1,
                                                  void* lower2, void* lower3, void* lower4)
{
    void* lowers[4];
    lowers[0] = lower1;
    lowers[1] = lower2;
    lowers[2] = lower3;
    lowers[3] = lower4;
    return finish_memmove_small(my_thread, dst, 4, lowers);
}

filc_aux_base_and_ptr filc_finish_memmove_small_5(filc_thread* my_thread, filc_ptr dst, void* lower1,
                                                  void* lower2, void* lower3, void* lower4,
                                                  void* lower5)
{
    void* lowers[5];
    lowers[0] = lower1;
    lowers[1] = lower2;
    lowers[2] = lower3;
    lowers[3] = lower4;
    lowers[4] = lower5;
    return finish_memmove_small(my_thread, dst, 5, lowers);
}

static PAS_ALWAYS_INLINE void copy_stack_to_heap_already_checked(
    filc_thread* my_thread, filc_ptr dst, void* src_payload, void* src_aux, size_t count,
    filc_word_alignment_mode dst_word_alignment_mode,
    filc_word_alignment_mode src_word_alignment_mode,
    filc_word_alignment_mode count_word_alignment_mode,
    filc_exit_allowed_mode exit_allowed,
    const filc_origin* passed_origin)
{
    filc_object* dst_object = filc_ptr_object_not_null(dst);
    char* dst_start = (char*)filc_ptr_ptr(dst);
    char* dst_lower = (char*)filc_object_lower(dst_object);

    if (PAS_ENABLE_TESTING) {
        char* dst_upper = (char*)filc_object_upper(dst_object);

        /* NOTE: It's tempting to want to assert that we're in bounds. But we cannot! It's possible
           that we stop being in bounds at any time due to an asynchronous free! And in that case it's
           still safe to finish the memcpy, it just means reporting the UAF later or not at all while
           wasting time on a memcpy to memory that will be (but hasn't yet been!) collected. */

        if (dst_word_alignment_mode)
            PAS_ASSERT(pas_is_aligned((uintptr_t)dst_start, FILC_WORD_SIZE));
        if (src_word_alignment_mode) {
            PAS_ASSERT(pas_is_aligned((uintptr_t)src_payload, FILC_WORD_SIZE));
            PAS_ASSERT(pas_is_aligned((uintptr_t)src_aux, FILC_WORD_SIZE));
        }
        if (count_word_alignment_mode)
            PAS_ASSERT(pas_is_aligned(count, FILC_WORD_SIZE));
    }

    if (count_word_alignment_mode)
        filc_memcpy_small_word_up(dst_start, src_payload, count);
    else
        filc_memcpy_small_up(dst_start, src_payload, count);

    char* dst_aux_ptr = filc_object_aux_ptr(dst_object);
    char* src_aux_ptr = src_word_alignment_mode ? (char*)src_aux
        : (char*)pas_round_down_to_power_of_2((uintptr_t)src_aux, FILC_WORD_SIZE);
    size_t dst_start_offset = dst_start - dst_lower;
    size_t src_start_offset = (char*)src_aux - src_aux_ptr;
    size_t dst_end_offset = dst_start_offset + count;
    memmove_aux_with_ptrs(my_thread, dst_aux_ptr, src_aux_ptr, dst_start_offset, src_start_offset,
                          dst_end_offset, dst_object, NULL, filc_small_size, dst_word_alignment_mode,
                          src_word_alignment_mode, count_word_alignment_mode, filc_heap_memory,
                          filc_stack_memory, exit_allowed, passed_origin);
}

static PAS_ALWAYS_INLINE void copy_heap_to_stack_already_checked(
    filc_thread* my_thread, void* dst_payload, void* dst_aux, filc_ptr src, size_t count,
    filc_word_alignment_mode dst_word_alignment_mode,
    filc_word_alignment_mode src_word_alignment_mode,
    filc_word_alignment_mode count_word_alignment_mode,
    filc_exit_allowed_mode exit_allowed,
    const filc_origin* passed_origin)
{
    filc_object* src_object = filc_ptr_object_not_null(src);
    char* src_start = (char*)filc_ptr_ptr(src);
    char* src_lower = (char*)filc_object_lower(src_object);

    if (PAS_ENABLE_TESTING) {
        char* src_upper = (char*)filc_object_upper(src_object);

        /* NOTE: It's tempting to want to assert that we're in bounds. But we cannot! It's possible
           that we stop being in bounds at any time due to an asynchronous free! And in that case it's
           still safe to finish the memcpy, it just means reporting the UAF later or not at all while
           wasting time on a memcpy to memory that will be (but hasn't yet been!) collected. */

        if (src_word_alignment_mode)
            PAS_ASSERT(pas_is_aligned((uintptr_t)src_start, FILC_WORD_SIZE));
        if (dst_word_alignment_mode) {
            PAS_ASSERT(pas_is_aligned((uintptr_t)dst_payload, FILC_WORD_SIZE));
            PAS_ASSERT(pas_is_aligned((uintptr_t)dst_aux, FILC_WORD_SIZE));
        }
        if (count_word_alignment_mode)
            PAS_ASSERT(pas_is_aligned(count, FILC_WORD_SIZE));
    }

    if (count_word_alignment_mode)
        filc_memcpy_small_word_up(dst_payload, src_start, count);
    else
        filc_memcpy_small_up(dst_payload, src_start, count);

    char* src_aux_ptr = filc_object_aux_ptr(src_object);
    char* dst_aux_ptr = dst_word_alignment_mode ? (char*)dst_aux
        : (char*)pas_round_down_to_power_of_2((uintptr_t)dst_aux, FILC_WORD_SIZE);
    size_t src_start_offset = src_start - src_lower;
    size_t dst_start_offset = (char*)dst_aux - dst_aux_ptr;
    size_t dst_end_offset = dst_start_offset + count;
    memmove_aux_with_ptrs(my_thread, dst_aux_ptr, src_aux_ptr, dst_start_offset, src_start_offset,
                          dst_end_offset, NULL, src_object, filc_small_size, dst_word_alignment_mode,
                          src_word_alignment_mode, count_word_alignment_mode, filc_stack_memory,
                          filc_heap_memory, exit_allowed, passed_origin);
}

static PAS_ALWAYS_INLINE void copy_stack_to_stack_already_checked(
    filc_thread* my_thread, void* dst_payload, void* dst_aux, void* src_payload, void* src_aux,
    size_t count, filc_word_alignment_mode dst_word_alignment_mode,
    filc_word_alignment_mode src_word_alignment_mode,
    filc_word_alignment_mode count_word_alignment_mode,
    filc_exit_allowed_mode exit_allowed,
    const filc_origin* passed_origin)
{
    if (count_word_alignment_mode)
        filc_memmove_small_word(dst_payload, src_payload, count);
    else
        filc_memmove_small(dst_payload, src_payload, count);

    char* src_aux_ptr = src_word_alignment_mode ? (char*)src_aux
        : (char*)pas_round_down_to_power_of_2((uintptr_t)src_aux, FILC_WORD_SIZE);
    char* dst_aux_ptr = dst_word_alignment_mode ? (char*)dst_aux
        : (char*)pas_round_down_to_power_of_2((uintptr_t)dst_aux, FILC_WORD_SIZE);
    size_t src_start_offset = (char*)src_aux - src_aux_ptr;
    size_t dst_start_offset = (char*)dst_aux - dst_aux_ptr;
    size_t dst_end_offset = dst_start_offset + count;
    memmove_aux_with_ptrs(my_thread, dst_aux_ptr, src_aux_ptr, dst_start_offset, src_start_offset,
                          dst_end_offset, NULL, NULL, filc_small_size, dst_word_alignment_mode,
                          src_word_alignment_mode, count_word_alignment_mode, filc_stack_memory,
                          filc_stack_memory, exit_allowed, passed_origin);
}

void filc_memmove_already_checked_stack_to_heap(
    filc_thread* my_thread, filc_ptr dst, void* src_payload, void* src_aux, size_t size,
    const filc_origin* origin)
{
    copy_stack_to_heap_already_checked(
        my_thread, dst, src_payload, src_aux, size, filc_not_word_aligned, filc_not_word_aligned,
        filc_not_word_aligned, filc_exit_allowed, origin);
}

static inline void* stack_ptr_lower(void* payload, void* aux, filc_stack_aux* stack_aux)
{
    uintptr_t offset = (char*)aux - (char*)stack_aux->lowers;
    return (char*)payload - offset;
}

static inline void* stack_ptr_upper(void* payload, void* aux, filc_stack_aux* stack_aux)
{
    return (char*)stack_ptr_lower(payload, aux, stack_aux) + FILC_WORD_SIZE * stack_aux->num_lowers;
}

static char* explicit_stack_ptr_to_new_str(void* payload, void* aux, filc_stack_aux* stack_aux)
{
    pas_allocation_config allocation_config;
    pas_string_stream stream;
    bmalloc_initialize_allocation_config(&allocation_config);
    pas_string_stream_construct(&stream, &allocation_config);
    pas_string_stream_printf(
        &stream, "%p,%p,%p,aux=%p,stack", payload, stack_ptr_lower(payload, aux, stack_aux),
        stack_ptr_upper(payload, aux, stack_aux), stack_aux->lowers);
    return pas_string_stream_take_string(&stream);
}

static void check_stack_access_with_name(
    void* payload, void* aux, filc_stack_aux* stack_aux, size_t size, filc_access_kind access_kind,
    const char* name)
{
    FILC_CHECK(
        payload >= stack_ptr_lower(payload, aux, stack_aux),
        NULL,
        "cannot %s %spointer with ptr < lower (%sptr = %s)",
        filc_access_kind_get_string(access_kind), fix_ptr_name(name), fix_ptr_name(name),
        explicit_stack_ptr_to_new_str(payload, aux, stack_aux));
    FILC_CHECK(
        payload < stack_ptr_upper(payload, aux, stack_aux),
        NULL,
        "cannot %s %spointer with ptr >= upper (%sptr = %s)",
        filc_access_kind_get_string(access_kind), fix_ptr_name(name), fix_ptr_name(name),
        explicit_stack_ptr_to_new_str(payload, aux, stack_aux));
    FILC_CHECK(
        size <= (uintptr_t)((char*)stack_ptr_upper(payload, aux, stack_aux) - (char*)payload),
        NULL,
        "cannot %s %zu bytes when upper - ptr = %zu (%sptr = %s)",
        filc_access_kind_get_string(access_kind), size,
        (size_t)((char*)stack_ptr_upper(payload, aux, stack_aux) - (char*)payload),
        fix_ptr_name(name), explicit_stack_ptr_to_new_str(payload, aux, stack_aux));
}

static PAS_NEVER_INLINE void memmove_stack_to_heap_fail(filc_ptr dst, void* src_payload, void* src_aux,
                                                        filc_stack_aux* src_stack_aux, size_t size,
                                                        const filc_origin* passed_origin)
{
    filc_thread* my_thread = filc_get_my_thread();

    fix_origin(passed_origin);

    FILC_DEFINE_FRAME("memmove");
    filc_push_frame(my_thread, frame);

    filc_check_access_with_name(dst, size, filc_write_access, "destination");
    check_stack_access_with_name(
        src_payload, src_aux, src_stack_aux, size, filc_read_access, "source");

    PAS_UNREACHABLE();
}

#define CHECK_STACK_BOUNDS_FAST(payload, aux, stack_aux, size, fail) do { \
        void* my_aux = (aux); \
        filc_stack_aux* my_stack_aux = (stack_aux); \
        if (my_aux < (void*)my_stack_aux->lowers || \
            my_aux >= (void*)(my_stack_aux->lowers + my_stack_aux->num_lowers) || \
            (size) > (size_t)((char*)(my_stack_aux->lowers + my_stack_aux->num_lowers) - \
                              (char*)my_aux)) \
            fail; \
    } while (false)

void filc_memmove_stack_to_heap(
    filc_thread* my_thread, filc_ptr dst, void* src_payload, void* src_aux,
    filc_stack_aux* src_stack_aux, size_t size, const filc_origin* origin)
{
    if (!size)
        return;
    
    filc_object* dst_object = filc_ptr_object(dst);

    if (!dst_object)
        memmove_stack_to_heap_fail(dst, src_payload, src_aux, src_stack_aux, size, origin);

    char* dst_start = (char*)filc_ptr_ptr(dst);

    char* dst_lower = (char*)filc_object_lower(dst_object);
    char* dst_upper = (char*)filc_object_upper(dst_object);

    CHECK_BOUNDS_FAST(
        dst_start, dst_lower, dst_upper, size,
        memmove_stack_to_heap_fail(dst, src_payload, src_aux, src_stack_aux, size, origin));
    CHECK_STACK_BOUNDS_FAST(
        src_payload, src_aux, src_stack_aux, size,
        memmove_stack_to_heap_fail(dst, src_payload, src_aux, src_stack_aux, size, origin));
    CHECK_WRITE_FAST(
        dst_object,
        memmove_stack_to_heap_fail(dst, src_payload, src_aux, src_stack_aux, size, origin));

    copy_stack_to_heap_already_checked(
        my_thread, dst, src_payload, src_aux, size, filc_not_word_aligned, filc_not_word_aligned,
        filc_not_word_aligned, filc_exit_allowed, origin);
}

void filc_memmove_already_checked_heap_to_stack(
    filc_thread* my_thread, void* dst_payload, void* dst_aux, filc_ptr src, size_t size)
{
    copy_heap_to_stack_already_checked(
        my_thread, dst_payload, dst_aux, src, size, filc_not_word_aligned, filc_not_word_aligned,
        filc_not_word_aligned, filc_exit_not_allowed, NULL);
}

static PAS_NEVER_INLINE void memmove_heap_to_stack_fail(void* dst_payload, void* dst_aux,
                                                        filc_stack_aux* dst_stack_aux, filc_ptr src,
                                                        size_t size, const filc_origin* passed_origin)
{
    filc_thread* my_thread = filc_get_my_thread();

    fix_origin(passed_origin);

    FILC_DEFINE_FRAME("memmove");
    filc_push_frame(my_thread, frame);

    check_stack_access_with_name(
        dst_payload, dst_aux, dst_stack_aux, size, filc_write_access, "destination");
    filc_check_access_with_name(src, size, filc_read_access, "source");

    PAS_UNREACHABLE();
}

void filc_memmove_heap_to_stack(
    filc_thread* my_thread, void* dst_payload, void* dst_aux, filc_stack_aux* dst_stack_aux,
    filc_ptr src, size_t size, const filc_origin* origin)
{
    if (!size)
        return;
    
    filc_object* src_object = filc_ptr_object(src);

    if (!src_object)
        memmove_heap_to_stack_fail(dst_payload, dst_aux, dst_stack_aux, src, size, origin);

    char* src_start = (char*)filc_ptr_ptr(src);

    char* src_lower = (char*)filc_object_lower(src_object);
    char* src_upper = (char*)filc_object_upper(src_object);

    CHECK_BOUNDS_FAST(
        src_start, src_lower, src_upper, size,
        memmove_heap_to_stack_fail(dst_payload, dst_aux, dst_stack_aux, src, size, origin));
    CHECK_STACK_BOUNDS_FAST(
        dst_payload, dst_aux, dst_stack_aux, size,
        memmove_heap_to_stack_fail(dst_payload, dst_aux, dst_stack_aux, src, size, origin));

    copy_heap_to_stack_already_checked(
        my_thread, dst_payload, dst_aux, src, size, filc_not_word_aligned, filc_not_word_aligned,
        filc_not_word_aligned, filc_exit_not_allowed, NULL);
}

void filc_memmove_already_checked_stack(
    filc_thread* my_thread, void* dst_payload, void* dst_aux, void* src_payload, void* src_aux,
    size_t size)
{
    copy_stack_to_stack_already_checked(
        my_thread, dst_payload, dst_aux, src_payload, src_aux, size, filc_not_word_aligned,
        filc_not_word_aligned, filc_not_word_aligned, filc_exit_not_allowed, NULL);
}

static PAS_NEVER_INLINE void memmove_stack_fail(void* dst_payload, void* dst_aux,
                                                filc_stack_aux* dst_stack_aux,
                                                void* src_payload, void* src_aux,
                                                filc_stack_aux* src_stack_aux,
                                                size_t size, const filc_origin* passed_origin)
{
    filc_thread* my_thread = filc_get_my_thread();

    fix_origin(passed_origin);

    FILC_DEFINE_FRAME("memmove");
    filc_push_frame(my_thread, frame);

    check_stack_access_with_name(
        dst_payload, dst_aux, dst_stack_aux, size, filc_write_access, "destination");
    check_stack_access_with_name(
        src_payload, src_aux, src_stack_aux, size, filc_read_access, "source");

    PAS_UNREACHABLE();
}

void filc_memmove_stack(
    filc_thread* my_thread, void* dst_payload, void* dst_aux, filc_stack_aux* dst_stack_aux,
    void* src_payload, void* src_aux, filc_stack_aux* src_stack_aux, size_t size,
    const filc_origin* origin)
{
    if (!size)
        return;

    CHECK_STACK_BOUNDS_FAST(
        dst_payload, dst_aux, dst_stack_aux, size,
        memmove_stack_fail(dst_payload, dst_aux, dst_stack_aux, src_payload, src_aux, src_stack_aux,
                           size, origin));
    CHECK_STACK_BOUNDS_FAST(
        src_payload, src_aux, src_stack_aux, size,
        memmove_stack_fail(dst_payload, dst_aux, dst_stack_aux, src_payload, src_aux, src_stack_aux,
                           size, origin));

    copy_stack_to_stack_already_checked(
        my_thread, dst_payload, dst_aux, src_payload, src_aux, size, filc_not_word_aligned,
        filc_not_word_aligned, filc_not_word_aligned, filc_exit_not_allowed, NULL);
}

filc_ptr filc_promote_already_checked_stack_to_heap_without_exiting(
    filc_thread* my_thread, void* payload, void* aux, size_t size)
{
    if (!size)
        return filc_ptr_forge_null();
    
    PAS_TESTING_ASSERT(pas_is_aligned(size, FILC_WORD_SIZE));

    filc_ptr result = filc_ptr_create_with_object_and_manual_tracking(
        allocate_impl(my_thread, size, 0, filc_exit_not_allowed));

    copy_stack_to_heap_already_checked(
        my_thread, result, payload, aux, size, filc_word_aligned, filc_word_aligned,
        filc_word_aligned, filc_exit_not_allowed, NULL);

    return result;
}

filc_ptr filc_promote_already_checked_stack_to_heap_with_alignment_without_exiting(
    filc_thread* my_thread, void* payload, void* aux, size_t size, size_t alignment)
{
    if (!size)
        return filc_ptr_forge_null();
    
    PAS_TESTING_ASSERT(pas_is_aligned(size, FILC_WORD_SIZE));

    filc_ptr result = filc_ptr_create_with_object_and_manual_tracking(
        allocate_aligned_impl(my_thread, size, alignment, 0, filc_exit_not_allowed, NULL));

    copy_stack_to_heap_already_checked(
        my_thread, result, payload, aux, size, filc_word_aligned, filc_word_aligned,
        filc_word_aligned, filc_exit_not_allowed, NULL);

    return result;
}

void filc_demote_word_aligned_already_checked_heap_to_stack_without_exiting(
    filc_ptr ptr, void* payload, void* aux, size_t size)
{
    copy_heap_to_stack_already_checked(
        NULL, payload, aux, ptr, size, filc_word_aligned, filc_word_aligned,
        filc_word_aligned, filc_exit_not_allowed, NULL);
}

void filc_demote_already_checked_heap_to_stack_without_exiting(
    filc_ptr ptr, void* payload, void* aux, size_t size)
{
    copy_heap_to_stack_already_checked(
        NULL, payload, aux, ptr, size, filc_word_aligned, filc_not_word_aligned,
        filc_not_word_aligned, filc_exit_not_allowed, NULL);
}

static filc_ptr promote_cc_to_heap(filc_thread* my_thread, size_t size)
{
    PAS_ASSERT(size <= filc_thread_cc_total_size(my_thread));

    if (!size)
        return filc_ptr_forge_null();

    /* The calling convention requires that the CC size is always a multiple of word size. */
    PAS_ASSERT(pas_is_aligned(size, FILC_WORD_SIZE));

    /* The CC buffer is not scanned by the GC, and the compiler can only root the named arguments;
       the varargs tail is not tracked, since the compiler cannot statically know how many
       arguments there are. So, this does all of its allocations without exiting: with no exits,
       there are no pollchecks, so the GC cannot observe the window of time when the pointers in
       the CC buffer are not tracked. The object that we return is tracked here and is then
       recorded by the compiler's prologue, at which point its aux makes the copied pointers
       visible to the GC. */
    filc_object* result_object = allocate_impl(
        my_thread, size, FILC_OBJECT_FLAG_READONLY, filc_exit_not_allowed);
    filc_thread_track_object(my_thread, result_object);

    size_t offset;
    for (offset = 0; offset < size; offset += FILC_WORD_SIZE) {
        *(filc_word*)((char*)filc_object_lower(result_object) + offset) =
            *(filc_word*)filc_thread_cc_slot_at_offset(my_thread, offset);
    }

    for (offset = 0; offset < size; offset += FILC_WORD_SIZE) {
        void* lower = filc_lower_or_box_get_lower(
            filc_lower_or_box_load_unfenced(
                filc_thread_cc_aux_slot_at_offset(my_thread, offset)));
        if (lower) {
            char* aux_ptr = filc_object_ensure_aux_ptr_without_exiting(my_thread, result_object);
            filc_store_barrier(my_thread, filc_object_for_lower(lower));
            filc_lower_or_box_store_unfenced_unbarriered(
                (filc_lower_or_box*)(aux_ptr + offset),
                filc_lower_or_box_create_lower(lower));
        }
    }

    return filc_ptr_create_with_object_and_manual_tracking(result_object);
}

static size_t demote_cc_from_heap(filc_thread* my_thread, filc_ptr ptr, const filc_origin* origin)
{
    if (!filc_ptr_ptr(ptr))
        return 0;
    
    FILC_CHECK(
        filc_ptr_object(ptr),
        origin,
        "cannot access ptr with null object (ptr = %s).",
        filc_ptr_to_new_string(ptr));
    FILC_CHECK(
        !(filc_object_get_flags(filc_ptr_object(ptr)) & FILC_OBJECT_FLAG_FREE),
        origin,
        "cannot access free object (ptr = %s).",
        filc_ptr_to_new_string(ptr));
    FILC_CHECK(
        !filc_object_is_special(filc_ptr_object(ptr)),
        origin,
        "cannot access special object (ptr = %s).",
        filc_ptr_to_new_string(ptr));
    FILC_CHECK(
        pas_is_aligned((uintptr_t)filc_ptr_ptr(ptr), FILC_WORD_SIZE),
        origin,
        "alignment requirement of %zu bytes not met; in this case ptr %% %zu = %zu (ptr = %s).",
        FILC_WORD_SIZE, FILC_WORD_SIZE, (size_t)filc_ptr_ptr(ptr) % FILC_WORD_SIZE,
        filc_ptr_to_new_string(ptr));
    FILC_CHECK(
        filc_ptr_ptr(ptr) >= filc_ptr_lower(ptr),
        origin,
        "cannot access pointer with ptr < lower (ptr = %s).",
        filc_ptr_to_new_string(ptr));

    size_t available = filc_ptr_available(ptr);
    if (!available)
        return 0;

    PAS_ASSERT(filc_ptr_ptr(ptr));
    PAS_ASSERT(pas_is_aligned(available, FILC_WORD_SIZE));
    
    filc_thread_ensure_cc_total_buffer(my_thread, available);

    size_t offset;
    for (offset = 0; offset < available; offset += FILC_WORD_SIZE) {
        *(filc_word*)filc_thread_cc_slot_at_offset(my_thread, offset) =
            *(filc_word*)((char*)filc_ptr_ptr(ptr) + offset);
    }

    char* aux_ptr = filc_ptr_aux_ptr(ptr);
    for (offset = 0; offset < available; offset += FILC_WORD_SIZE) {
        void* lower;
        if (aux_ptr) {
            lower = filc_lower_or_box_extract_lower(
                filc_lower_or_box_load_unfenced((filc_lower_or_box*)(
                                                    aux_ptr + filc_ptr_offset(ptr) + offset)));
        } else
            lower = NULL;
        filc_lower_or_box_store_unfenced_unbarriered(
            filc_thread_cc_aux_slot_at_offset(my_thread, offset),
            filc_lower_or_box_create_lower(lower));
    }

    return available;
}

filc_ptr filc_promote_args_to_heap(filc_thread* my_thread, size_t size)
{
    filc_native_frame native_frame;
    filc_push_native_frame(my_thread, &native_frame);

    filc_ptr result = promote_cc_to_heap(my_thread, size);

    filc_pop_native_frame(my_thread, &native_frame);

    return result;
}

size_t filc_prepare_to_return_with_data(filc_thread* my_thread, filc_ptr rets,
                                        const filc_origin* origin)
{
    /* The CC buffer is not scanned by the GC, but we don't have to track the pointers that we put
       in it: there are no GC safepoints between here and the caller recording the return value. */
    return demote_cc_from_heap(my_thread, rets, origin);
}

filc_exception_and_ptr filc_native_zcall(filc_thread* my_thread, filc_ptr callee_ptr, filc_ptr args_ptr)
{
    size_t arg_size = demote_cc_from_heap(my_thread, args_ptr, NULL);
    
    filc_check_function_call(callee_ptr);

    filc_lock_top_native_frame(my_thread);
    pizlonated_return_value result =
        ((pizlonated_function)((filc_function*)filc_ptr_ptr(callee_ptr))->generic_entrypoint)(
            my_thread, filc_ptr_lower(callee_ptr), arg_size);
    filc_unlock_top_native_frame(my_thread);

    if (result.has_exception)
        return filc_exception_and_ptr_with_exception();
    
    return filc_exception_and_ptr_with_ptr(
        promote_cc_to_heap(my_thread, result.return_size));
}

void filc_native_zmemset(filc_thread* my_thread, filc_ptr dst_ptr, unsigned value, size_t count)
{
    memset_impl(my_thread, dst_ptr, value, count, NULL);
}

void filc_native_zmemmove(filc_thread* my_thread, filc_ptr dst_ptr, filc_ptr src_ptr, size_t count)
{
    memmove_impl(my_thread, dst_ptr, src_ptr, count, filc_exit_allowed, NULL);
}

void filc_native_zsetcap(filc_thread* my_thread, filc_ptr dst_ptr, filc_ptr object_ptr, size_t size)
{
    /* FIXME: This could be optimized a lot. */

    static const bool verbose = false;
    
    if (verbose) {
        pas_log("zsetcap(");
        filc_ptr_dump(dst_ptr, pas_log_stream);
        pas_log(", ");
        filc_object_dump(filc_ptr_object(object_ptr), pas_log_stream);
        pas_log(", %zu)\n", size);
    }

    FILC_CHECK(
        pas_is_aligned(size, FILC_WORD_SIZE),
        NULL,
        "size argument must be multiple of pointer size (size = %zu).",
        size);
    filc_check_aligned_write(dst_ptr, size, FILC_WORD_SIZE);

    void* lower = filc_ptr_lower(object_ptr);
    char* aux_ptr = filc_ptr_ensure_aux_ptr(my_thread, dst_ptr);
    size_t offset_begin = filc_ptr_offset(dst_ptr);
    size_t offset_end = offset_begin + size;
    filc_store_barrier(my_thread, filc_object_for_lower(lower));
    size_t offset;
    for (offset = offset_begin; offset < offset_end; offset += FILC_WORD_SIZE) {
        filc_lower_or_box* lower_or_box_ptr = (filc_lower_or_box*)(aux_ptr + offset);
        filc_lower_or_box_store_unfenced_unbarriered(
            lower_or_box_ptr, filc_lower_or_box_create_lower(lower));
        if (filc_pollcheck(my_thread, NULL)) {
            check_accessible(dst_ptr);
            filc_store_barrier(my_thread, filc_object_for_lower(lower));
        }
    }
}

static char* finish_check_and_get_new_str(char* base, size_t length)
{
    char* result = (char*)bmalloc_allocate(length + 1);
    memcpy(result, base, length + 1);
    FILC_ASSERT(!result[length], NULL);
    return result;
}

char* filc_check_and_get_new_str(filc_ptr str)
{
    size_t available;
    size_t length;
    filc_check_access(str, 1, filc_read_access);
    available = filc_ptr_available(str);
    length = strnlen((char*)filc_ptr_ptr(str), available);
    FILC_ASSERT(length < available, NULL);
    FILC_ASSERT(length + 1 <= available, NULL);

    return finish_check_and_get_new_str((char*)filc_ptr_ptr(str), length);
}

char* filc_check_and_get_new_str_for_valid_range(char* base, size_t size)
{
    size_t length;
    FILC_ASSERT(size, NULL);
    length = strnlen(base, size);
    FILC_ASSERT(length < size, NULL);
    FILC_ASSERT(length + 1 <= size, NULL);

    return finish_check_and_get_new_str(base, length);
}

char* filc_check_and_get_new_str_or_null(filc_ptr ptr)
{
    if (filc_ptr_ptr(ptr))
        return filc_check_and_get_new_str(ptr);
    return NULL;
}

char* filc_check_and_get_tmp_str(filc_thread* my_thread, filc_ptr ptr)
{
    char* result = filc_check_and_get_new_str(ptr);
    filc_defer_bmalloc_deallocate(my_thread, result);
    return result;
}

char* filc_check_and_get_tmp_str_for_valid_range(filc_thread* my_thread, char* base, size_t size)
{
    char* result = filc_check_and_get_new_str_for_valid_range(base, size);
    filc_defer_bmalloc_deallocate(my_thread, result);
    return result;
}

char* filc_check_and_get_tmp_str_or_null(filc_thread* my_thread, filc_ptr ptr)
{
    char* result = filc_check_and_get_new_str_or_null(ptr);
    filc_defer_bmalloc_deallocate(my_thread, result);
    return result;
}

filc_ptr filc_strdup(filc_thread* my_thread, const char* str)
{
    if (!str)
        return filc_ptr_forge_null();
    size_t size = strlen(str) + 1;
    filc_ptr result = filc_ptr_create_with_object(my_thread, filc_allocate(my_thread, size));
    filc_memcpy_with_exit(my_thread, filc_ptr_ptr(result), str, size);
    return result;
}

static void push_initialization_stack(void)
{
    PAS_TESTING_ASSERT(filc_thread_is_entered(filc_get_my_thread()));
    filc_raw_ptr_array_add(&filc_global_initialization_stack_of_stacks, filc_raw_ptr_array_create());
}

static void pop_initialization_stack(void)
{
    PAS_TESTING_ASSERT(filc_thread_is_entered(filc_get_my_thread()));
    filc_raw_ptr_array* stack = (filc_raw_ptr_array*)filc_raw_ptr_array_pop(
        &filc_global_initialization_stack_of_stacks);
    PAS_ASSERT(stack);
    PAS_ASSERT(!stack->size);
    filc_raw_ptr_array_destroy(stack);
}

static void lock_global_initialization(filc_thread* my_thread)
{
    if (my_thread == filc_global_initialization_thread) {
        PAS_ASSERT(filc_global_initialization_depth);
        filc_global_initialization_depth++;
        PAS_ASSERT(filc_global_initialization_depth);
        PAS_ASSERT(filc_global_initialization_stack_of_stacks.size >= 1);
        return;
    }
    
    filc_lock_lock(my_thread, &filc_global_initialization_lock);
    PAS_ASSERT(!filc_global_initialization_thread);
    PAS_ASSERT(!filc_global_initialization_depth);
    PAS_ASSERT(!filc_global_initialization_stack_of_stacks.size);
    filc_global_initialization_thread = my_thread;
    filc_global_initialization_depth = 1;
    push_initialization_stack();
}

static void unlock_global_initialization(filc_thread* my_thread)
{
    PAS_ASSERT(filc_global_initialization_thread == my_thread);
    PAS_ASSERT(filc_global_initialization_depth);

    if (--filc_global_initialization_depth)
        return;

    PAS_ASSERT(filc_global_initialization_stack_of_stacks.size == 1);
    PAS_ASSERT(!filc_global_initialization_map.key_count);
    pop_initialization_stack();
    filc_global_initialization_thread = NULL;
    filc_global_initialization_depth = 0;
    filc_global_initialization_lock_unlock();
}

bool filc_global_initialization_start(filc_thread* my_thread, const filc_origin* passed_origin,
                                      filc_ptr* pizlonated_gptr, filc_object* object)
{
    static const bool verbose = false;

    if (verbose)
        pas_log("initializing global (gptr = %p, object = %p)\n", pizlonated_gptr, object);
    
    PAS_ASSERT(filc_thread_is_entered(my_thread));
    
    if (passed_origin)
        my_thread->top_frame->origin = passed_origin;

    char stack_slot;
    if ((char*)&stack_slot < (char*)my_thread->stack_limit)
        filc_stack_overflow_failure_impl();

    lock_global_initialization(my_thread);

    filc_testing_validate_object(object, NULL);

    pas_allocation_config allocation_config;
    filc_global_initialization_work_item_hash_map_add_result add_result;
    
    filc_ptr gptr_value = filc_flight_ptr_load_atomic_unfenced_with_manual_tracking(pizlonated_gptr);
    if (filc_ptr_ptr(gptr_value)) {
        PAS_ASSERT(filc_ptr_object(gptr_value));
        PAS_ASSERT(filc_ptr_lower(gptr_value) == filc_ptr_ptr(gptr_value));
        PAS_ASSERT(filc_ptr_object(gptr_value) == object);
        /* This case happens if there is a race like this:
           
           Thread #1: runs global fast path for g_foo, but it's NULL, so it starts to create its
                      context, but doesn't get as far as locking the lock.
           Thread #2: runs global fast path for g_foo, it's NULL, so it runs the initializer, including
                      locking/unlocking the initialization lock and all that.
           Thread #1: finally gets the lock and calls this function, and we find that the global is
                      already initialized. */
        if (verbose)
            pas_log("was already initialized\n");
        /* We might not be getting a load-load dependency to fence accesses to the global, so do a
           fence. */
        pas_fence();
        goto return_false;
    }
    
    PAS_ASSERT(!filc_ptr_object(gptr_value));

    bmalloc_initialize_allocation_config(&allocation_config);

    add_result =
        filc_global_initialization_work_item_hash_map_add(
            &filc_global_initialization_map, pizlonated_gptr, NULL, &allocation_config);
    if (!add_result.is_new_entry) {
        if (verbose)
            pas_log("was already seen\n");
        PAS_ASSERT(add_result.entry->generation <= filc_global_initialization_stack_of_stacks.size);
        FILC_CHECK(
            add_result.entry->generation == filc_global_initialization_stack_of_stacks.size,
            NULL,
            "attempted to use global variable that is currently being initialized.");
        filc_object* existing_object = add_result.entry->object;
        PAS_ASSERT(existing_object == object);
        goto return_false;
    }

    if (verbose)
        pas_log("going to initialize object = %s\n", filc_object_to_new_string(object));

    /* In JIT mode, we have globals that are not really global and they are in a SCC with the
       executable module object. */
    if (filc_object_get_flags(object) & FILC_OBJECT_FLAG_GLOBAL) {
        filc_global_variable_roots_lock_lock();
        filc_object_array_push(&filc_global_variable_roots, object);
        filc_global_variable_roots_lock_unlock();
    }

    add_result.entry->pizlonated_gptr = pizlonated_gptr;
    add_result.entry->generation = filc_global_initialization_stack_of_stacks.size;
    add_result.entry->object = object;
    filc_raw_ptr_array_add((filc_raw_ptr_array*)filc_raw_ptr_array_top(
                               &filc_global_initialization_stack_of_stacks),
                           pizlonated_gptr);

    return true;

return_false:
    unlock_global_initialization(my_thread);
    return false;
}

static void finish_initialization_generation(filc_thread* my_thread)
{
    static const bool verbose = false;

    if (verbose)
        pas_log("finishing initialization generation.\n");

    filc_global_initialization_lock_assert_held();
    PAS_ASSERT(filc_global_initialization_thread == my_thread);
    PAS_ASSERT(filc_global_initialization_depth);
    PAS_ASSERT(filc_global_initialization_stack_of_stacks.size);
    
    pas_store_store_fence();

    filc_raw_ptr_array* stack = (filc_raw_ptr_array*)filc_raw_ptr_array_top(
        &filc_global_initialization_stack_of_stacks);
    PAS_ASSERT(stack);

    pas_allocation_config allocation_config;
    bmalloc_initialize_allocation_config(&allocation_config);

    size_t index;
    for (index = stack->size; index--;) {
        filc_global_initialization_work_item work_item =
            filc_global_initialization_work_item_hash_map_take(
                &filc_global_initialization_map, (filc_ptr*)stack->array[index], NULL,
                &allocation_config);
        PAS_ASSERT(!filc_global_initialization_work_item_is_empty_or_deleted(work_item));
        PAS_ASSERT(work_item.generation == filc_global_initialization_stack_of_stacks.size);
        if (!work_item.object) {
            /* This is an ifunc, and those are initialized separately from here. The important thing
               is just to remove them from the map (which we have done). */
            continue;
        }
        PAS_TESTING_ASSERT(filc_ptr_is_totally_null(*work_item.pizlonated_gptr));
        filc_testing_validate_object(work_item.object, NULL);
        filc_flight_ptr_store_atomic_unfenced_without_barrier(
            work_item.pizlonated_gptr,
            filc_ptr_create_with_object_and_manual_tracking(work_item.object));
    }

    stack->size = 0;
}

void filc_global_initialization_end(filc_thread* my_thread)
{
    PAS_ASSERT(filc_global_initialization_depth >= 1);

    if (filc_global_initialization_depth == 1)
        finish_initialization_generation(my_thread);

    unlock_global_initialization(my_thread);
}

filc_ptr filc_call_ifunc(filc_thread* my_thread, const filc_origin* passed_origin,
                         filc_ptr* pizlonated_gptr, filc_ptr ifunc)
{
    static const bool verbose = false;
    
    PAS_ASSERT(filc_thread_is_entered(my_thread));
    
    if (passed_origin)
        my_thread->top_frame->origin = passed_origin;

    lock_global_initialization(my_thread);

    filc_ptr gptr_value = filc_flight_ptr_load_atomic_unfenced_with_manual_tracking(pizlonated_gptr);
    if (filc_ptr_ptr(gptr_value)) {
        PAS_ASSERT(filc_ptr_object(gptr_value));
        PAS_ASSERT(filc_ptr_lower(gptr_value) == filc_ptr_ptr(gptr_value));
        /* This case happens if there is a race like this:
           
           Thread #1: runs global fast path for g_foo, but it's NULL, so it starts to create its
                      context, but doesn't get as far as locking the lock.
           Thread #2: runs global fast path for g_foo, it's NULL, so it runs the initializer, including
                      locking/unlocking the initialization lock and all that.
           Thread #1: finally gets the lock and calls this function, and we find that the global is
                      already initialized. */
        if (verbose)
            pas_log("was already initialized\n");
        unlock_global_initialization(my_thread);
        return gptr_value;
    }

    pas_allocation_config allocation_config;
    bmalloc_initialize_allocation_config(&allocation_config);
    
    filc_global_initialization_work_item_hash_map_add_result add_result =
        filc_global_initialization_work_item_hash_map_add(
            &filc_global_initialization_map, pizlonated_gptr, NULL, &allocation_config);
    if (!add_result.is_new_entry) {
        if (verbose)
            pas_log("was already seen\n");
        PAS_ASSERT(add_result.entry->generation < filc_global_initialization_stack_of_stacks.size);
        PAS_ASSERT(!add_result.entry->object);
        filc_safety_panic(NULL, "attempted to use ifunc-resolved global recursively.");
    }

    add_result.entry->pizlonated_gptr = pizlonated_gptr;
    add_result.entry->generation = filc_global_initialization_stack_of_stacks.size;
    add_result.entry->object = NULL;
    filc_raw_ptr_array_add((filc_raw_ptr_array*)filc_raw_ptr_array_top(
                               &filc_global_initialization_stack_of_stacks),
                           pizlonated_gptr);

    push_initialization_stack();

    /* It's likely that we have a top native frame and it's not locked. Lock it to prevent assertions
       in that case. */
    bool was_top_native_frame_unlocked =
        my_thread->top_native_frame && !my_thread->top_native_frame->locked;
    if (was_top_native_frame_unlocked)
        filc_lock_top_native_frame(my_thread);

    FILC_DEFINE_FRAME("call_ifunc");
    filc_push_frame(my_thread, frame);

    filc_native_frame native_frame;
    filc_push_native_frame(my_thread, &native_frame);

    filc_ptr result = filc_call_user_ptr_void(my_thread, ifunc);
    filc_store_barrier(my_thread, filc_ptr_object(result));
    filc_global_variable_roots_lock_lock();
    filc_object_array_push(&filc_global_variable_root_ptrs, filc_ptr_object(result));
    filc_global_variable_roots_lock_unlock();

    filc_pop_native_frame(my_thread, &native_frame);
    filc_pop_frame(my_thread, frame);

    if (was_top_native_frame_unlocked)
        filc_unlock_top_native_frame(my_thread);

    finish_initialization_generation(my_thread);

    /* Now we make the ifunc properly initialized, because we know that anything it could have
       referenced is properly initialized. */
    pas_store_store_fence();
    filc_flight_ptr_store_atomic_unfenced(my_thread, pizlonated_gptr, result);
    
    pop_initialization_stack();

    filc_global_initialization_end(my_thread);
    return result;
}

static filc_ptr get_constant_value(filc_thread* my_thread, filc_constant_kind kind, void* target)
{
    switch (kind) {
    case filc_global_constant: {
        if (!target) {
            /* This happens if target is a weak symbol. */
            return filc_ptr_forge_null();
        }
        filc_ptr result = ((pizlonated_getter)target)(my_thread, NULL);
        PAS_ASSERT(filc_ptr_object(result));
        PAS_ASSERT(filc_ptr_ptr(result));
        return result;
    }
    case filc_expr_constant: {
        filc_constexpr_node* node = (filc_constexpr_node*)target;
        switch (node->opcode) {
        case filc_constexpr_add_ptr_immediate:
            return filc_ptr_with_offset(
                get_constant_value(my_thread, node->left_kind, node->left_target),
                node->right_value);
        }
        PAS_ASSERT(!"Bad constexpr opcode");
    } }
    PAS_ASSERT(!"Bad relocation kind");
    return filc_ptr_forge_null();
}

void filc_execute_constant_relocations(
    filc_thread* my_thread, filc_object* constant, filc_constant_relocation* relocations,
    size_t num_relocations)
{
    static const bool verbose = false;
    size_t index;
    PAS_ASSERT(constant);
    PAS_ASSERT(my_thread);
    PAS_ASSERT(filc_thread_is_entered(my_thread));
    if (verbose)
        pas_log("Executing constant relocations!\n");
    /* Nothing here needs to be atomic, since the constant doesn't become visible to the universe
       until initialization ends. */
    char* payload_ptr = (char*)filc_object_lower(constant);
    char* aux_ptr = filc_object_aux_ptr(constant);
    PAS_ASSERT(payload_ptr);
    PAS_ASSERT(aux_ptr);
    for (index = num_relocations; index--;) {
        filc_constant_relocation* relocation;
        relocation = relocations + index;
        PAS_ASSERT(pas_is_aligned(relocation->offset, FILC_WORD_SIZE));
        filc_ptr value = get_constant_value(my_thread, relocation->kind, relocation->target);
        void** raw_ptr_ptr = (void**)(payload_ptr + relocation->offset);
        filc_lower_or_box* lower_or_box_ptr = (filc_lower_or_box*)(aux_ptr + relocation->offset);
        PAS_ASSERT(!*raw_ptr_ptr);
        PAS_ASSERT(filc_lower_or_box_is_null(filc_lower_or_box_load_unfenced(lower_or_box_ptr)));
        *raw_ptr_ptr = filc_ptr_ptr(value);
        filc_lower_or_box_store_unfenced_unbarriered(
            lower_or_box_ptr, filc_lower_or_box_create_lower(filc_ptr_lower(value)));
    }
}

void filc_set_user_environment(filc_thread* my_thread,
                               int argc, char** native_argv,
                               filc_ptr argv, filc_ptr environ, filc_ptr auxv)
{
    PAS_ASSERT(!user_environment_is_set);

    /* This is needed to support setproctitle. */
    filc_setproctitle_initialize(argc, native_argv);
    
    user_argc = argc;
    filc_flight_ptr_store(my_thread, &user_argv, argv);
    filc_flight_ptr_store(my_thread, &user_environ, environ);
    filc_flight_ptr_store(my_thread, &user_auxv, auxv);
    user_environment_is_set = true;
}

bool filc_is_user_environment_set(void)
{
    return user_environment_is_set;
}

int filc_get_user_argc(void)
{
    PAS_ASSERT(user_environment_is_set);
    return user_argc;
}

filc_ptr filc_get_user_argv(void)
{
    PAS_ASSERT(user_environment_is_set);
    /* Don't need tracking because the global is monotonic. */
    return filc_flight_ptr_load_with_manual_tracking(&user_argv);
}

filc_ptr filc_get_user_environ(void)
{
    PAS_ASSERT(user_environment_is_set);
    /* Don't need tracking because the global is monotonic. */
    return filc_flight_ptr_load_with_manual_tracking(&user_environ);
}

filc_ptr filc_get_user_auxv(void)
{
    PAS_ASSERT(user_environment_is_set);
    /* Don't need tracking because the global is monotonic. */
    return filc_flight_ptr_load_with_manual_tracking(&user_auxv);
}

bool filc_did_run_deferred_global_ctors = false;
bool filc_did_clear_deferred_global_ctors = false;
pas_lock filc_deferred_global_ctors_lock = PAS_LOCK_INITIALIZER;
filc_ptr_array filc_deferred_global_ctors = FILC_PTR_ARRAY_INITIALIZER;

static void run_global_ctor(filc_thread* my_thread, filc_ptr global_ctor)
{
    static const bool verbose = false;

    if (verbose) {
        pas_log("Running global ctor ");
        filc_ptr_dump(global_ctor, pas_log_stream);
        pas_log("\n");
    }
    
    if (!filc_run_global_ctors) {
        /* NOTE: This is an internal flag that is only useful for debugging, and it's quite dangerous
           in the sense that it's likely to put whatever program you're running into a weird (but
           still memory-safe) state. 
        
           The only way to get here is putting FILC_RUN_GLOBAL_CTORS=0 into the environment.
        
           And, I might deprecate this option at any time. */
        pas_log("filc: skipping global ctor.\n");
        return;
    }

    FILC_DEFINE_FRAME("run_global_ctor");
    filc_push_frame(my_thread, frame);

    filc_call_user_void_int_ptr_ptr(
        my_thread, global_ctor, filc_get_user_argc(), filc_get_user_argv(), filc_get_user_environ());

    filc_pop_frame(my_thread, frame);
}

void filc_defer_or_run_global_ctor(filc_ptr global_ctor)
{
    filc_thread* my_thread;
    if (is_initialized)
        my_thread = filc_get_my_thread();
    else
        my_thread = NULL;

    pas_lock_lock(&filc_deferred_global_ctors_lock);
    if (filc_did_run_deferred_global_ctors) {
        PAS_ASSERT(my_thread);
        pas_lock_unlock(&filc_deferred_global_ctors_lock);
        filc_enter(my_thread);
        run_global_ctor(my_thread, global_ctor);
        filc_exit(my_thread);
        return;
    }

    /* Weird fact: this will run before the runtime is initialized, so my_thread will be NULL, and
       it doesn't matter because we only use the thread for store barriers, which won't run because
       the marking state is not_marking. */
    filc_ptr_array_add(my_thread, &filc_deferred_global_ctors, global_ctor);
    pas_lock_unlock(&filc_deferred_global_ctors_lock);
}

void filc_run_deferred_global_ctors(filc_thread* my_thread)
{
    pas_lock_lock(&filc_deferred_global_ctors_lock);
    FILC_CHECK(
        !filc_did_run_deferred_global_ctors,
        NULL,
        "cannot run deferred global constructors twice.");
    PAS_ASSERT(!filc_did_clear_deferred_global_ctors);
    filc_did_run_deferred_global_ctors = true;
    /* It's important to run the destructors in exactly the order in which they were deferred, since
       this allows us to match the priority semantics despite not having the priority. */
    for (size_t index = 0; index < filc_deferred_global_ctors.size; ++index) {
        filc_ptr global_ctor = filc_ptr_array_get(my_thread, &filc_deferred_global_ctors, index);
        pas_lock_unlock(&filc_deferred_global_ctors_lock);
        run_global_ctor(my_thread, global_ctor);
        pas_lock_lock(&filc_deferred_global_ctors_lock);
    }
    filc_did_clear_deferred_global_ctors = true;
    filc_ptr_array_destruct(&filc_deferred_global_ctors);
    pas_lock_unlock(&filc_deferred_global_ctors_lock);
}

void filc_run_global_dtor(filc_ptr global_dtor)
{
    if (!filc_run_global_dtors) {
        /* NOTE: This is an internal flag only used for debugging, and I might deprecate it at any
           time. */
        pas_log("filc: skipping global dtor.\n");
        return;
    }
    
    filc_thread* my_thread = filc_get_my_thread();
    
    filc_enter(my_thread);

    FILC_DEFINE_FRAME("run_global_dtor");
    filc_push_frame(my_thread, frame);

    filc_call_user_void(my_thread, global_dtor);

    filc_pop_frame(my_thread, frame);
    filc_exit(my_thread);
}

void filc_native_zrun_deferred_global_ctors(filc_thread* my_thread)
{
    filc_run_deferred_global_ctors(my_thread);
}

void filc_origin_dump_all_inline_default(const filc_origin* origin, pas_stream* stream)
{
    pas_stream_printf(stream, "    ");
    filc_origin_dump_all_inline(origin, " (inlined)\n    ", stream);
    pas_stream_printf(stream, "\n");
}

void filc_thread_dump_stack(filc_thread* thread, pas_stream* stream)
{
    filc_frame* frame;
    for (frame = thread->top_frame; frame; frame = frame->parent)
        filc_origin_dump_all_inline_default(frame->origin, stream);
}

PAS_NEVER_INLINE PAS_NO_RETURN void filc_panic_impl(
    const filc_origin* origin, const char* prefix, const char* kind_string, const char* format,
    va_list args)
{
    filc_panic_context* panic_context = filc_start_panicking();
    fix_origin(origin);
    filc_panic_context_printf(panic_context, "%s: ", prefix);
    filc_panic_context_vprintf(panic_context, format, args);
    filc_panic_context_printf(panic_context, "\n");
    filc_thread_dump_stack(filc_get_my_thread(), filc_panic_context_stream(panic_context));
    filc_finish_panicking(panic_context, kind_string);
}

PAS_NEVER_INLINE PAS_NO_RETURN void filc_safety_panic(
    const filc_origin* origin, const char* format, ...)
{
    va_list args;
    va_start(args, format);
    filc_panic_impl(
        origin, "filc safety error", "thwarted a futile attempt to violate memory safety.",
        format, args);
}

PAS_NEVER_INLINE PAS_NO_RETURN void filc_internal_panic(
    const filc_origin* origin, const char* format, ...)
{
    va_list args;
    va_start(args, format);
    filc_panic_impl(
        origin, "filc internal error", "internal Fil-C error (it's probably a bug).",
        format, args);
}

PAS_NEVER_INLINE PAS_NO_RETURN void filc_user_panic(
    const filc_origin* origin, const char* format, ...)
{
    va_list args;
    va_start(args, format);
    filc_panic_impl(origin, "filc user error", "user thwarted themselves.", format, args);
}

void filc_error(const char* reason, const filc_origin* origin)
{
    filc_safety_panic(origin, "%s", reason);
}

void filc_system_mutex_lock(filc_thread* my_thread, pas_system_mutex* lock)
{
    if (pas_system_mutex_try_lock(lock))
        return;

    filc_exit(my_thread);
    pas_system_mutex_lock(lock);
    filc_enter(my_thread);
}

void filc_lock_lock(filc_thread* my_thread, pas_lock* lock)
{
    if (pas_lock_try_lock(lock))
        return;

    filc_exit(my_thread);
    pas_lock_lock(lock);
    filc_enter(my_thread);
}

static void print_str(const char* str)
{
    size_t length;
    length = strlen(str);
    while (length) {
        ssize_t result = write(2, str, length);
        PAS_ASSERT(result);
        if (result < 0 && errno == EINTR)
            continue;
        PAS_ASSERT(result > 0);
        PAS_ASSERT((size_t)result <= length);
        str += result;
        length -= result;
    }
}

void filc_native_zprint(filc_thread* my_thread, filc_ptr str_ptr)
{
    print_str(filc_check_and_get_tmp_str(my_thread, str_ptr));
}

void filc_native_zprint_long(filc_thread* my_thread, long x)
{
    PAS_UNUSED_PARAM(my_thread);
    char buf[100];
    snprintf(buf, sizeof(buf), "%ld", x);
    print_str(buf);
}

void filc_native_zprint_ptr(filc_thread* my_thread, filc_ptr ptr)
{
    PAS_UNUSED_PARAM(my_thread);
    pas_allocation_config allocation_config;
    pas_string_stream stream;
    bmalloc_initialize_allocation_config(&allocation_config);
    pas_string_stream_construct(&stream, &allocation_config);
    filc_ptr_dump(ptr, &stream.base);
    print_str(pas_string_stream_get_string(&stream));
    pas_string_stream_destruct(&stream);
}

void filc_native_zerror(filc_thread* my_thread, filc_ptr ptr)
{
    PAS_UNUSED_PARAM(my_thread);
    char* str = filc_check_and_get_new_str(ptr);
    filc_user_panic(NULL, "%s", str);
}

void filc_native_zsafety_error(filc_thread* my_thread, filc_ptr ptr)
{
    PAS_UNUSED_PARAM(my_thread);
    char* str = filc_check_and_get_new_str(ptr);
    filc_safety_panic(NULL, "%s", str);
}

size_t filc_native_zstrlen(filc_thread* my_thread, filc_ptr ptr)
{
    return strlen(filc_check_and_get_tmp_str(my_thread, ptr));
}

int filc_native_zisdigit(filc_thread* my_thread, int chr)
{
    PAS_UNUSED_PARAM(my_thread);
    return isdigit(chr);
}

bool filc_native_zis_runtime_testing_enabled(filc_thread* my_thread)
{
    PAS_UNUSED_PARAM(my_thread);
    return !!PAS_ENABLE_TESTING;
}

void filc_native_zvalidate_ptr(filc_thread* my_thread, filc_ptr ptr)
{
    PAS_UNUSED_PARAM(my_thread);
    filc_validate_ptr(ptr, NULL);
}

unsigned long long filc_native_zgc_completed_cycle(filc_thread* my_thread)
{
    PAS_UNUSED_PARAM(my_thread);
    return fugc_completed_cycle();
}

unsigned long long filc_native_zgc_requested_cycle(filc_thread* my_thread)
{
    PAS_UNUSED_PARAM(my_thread);
    return fugc_requested_cycle();
}

unsigned long long filc_native_zgc_try_request(filc_thread* my_thread)
{
    filc_exit(my_thread);
    uint64_t result = fugc_request();
    filc_enter(my_thread);
    return result;
}

unsigned long long filc_native_zgc_request_fresh(filc_thread* my_thread)
{
    filc_exit(my_thread);
    uint64_t result = fugc_request_fresh();
    filc_enter(my_thread);
    return result;
}

void filc_native_zgc_wait(filc_thread* my_thread, unsigned long long cycle)
{
    filc_exit(my_thread);
    fugc_wait(cycle);
    filc_enter(my_thread);
}

bool filc_native_zgc_is_stw(filc_thread* my_thread)
{
    PAS_UNUSED_PARAM(my_thread);
    return fugc_should_stop_the_world;
}

bool filc_native_zgc_is_scribbling(filc_thread* my_thread)
{
    PAS_UNUSED_PARAM(my_thread);
    return fugc_should_scribble;
}

bool filc_native_zgc_is_verifying(filc_thread* my_thread)
{
    PAS_UNUSED_PARAM(my_thread);
    return fugc_should_verify;
}

void filc_native_zscavenge_synchronously(filc_thread* my_thread)
{
    filc_exit(my_thread);
    pas_scavenger_run_synchronously_now();
    filc_enter(my_thread);
}

void filc_native_zscavenger_suspend(filc_thread* my_thread)
{
    filc_exit(my_thread);
    pas_scavenger_suspend();
    filc_enter(my_thread);
}

void filc_native_zscavenger_resume(filc_thread* my_thread)
{
    filc_exit(my_thread);
    pas_scavenger_resume();
    filc_enter(my_thread);
}

void filc_native_zlock_runtime_threads(filc_thread* my_thread)
{
    filc_exit(my_thread);
    pas_scavenger_lock_thread();
    fugc_lock_threads();
    filc_enter(my_thread);
}

void filc_native_zdump_pas_status(filc_thread* my_thread)
{
    filc_exit(my_thread);
    pas_status_reporter_print_everything();
    filc_enter(my_thread);
}

void filc_native_zset_scavenger_periods_to_1ms(filc_thread* my_thread)
{
    filc_exit(my_thread);
    pas_scavenger_suspend();
    pas_scavenger_deep_sleep_timeout_in_milliseconds = 1.;
    pas_scavenger_period_in_milliseconds = 1.;
    pas_scavenger_max_epoch_delta = 1000ll * 1000ll;
    pas_scavenger_resume();
    filc_enter(my_thread);
}

size_t filc_native_zgc_page_size(filc_thread* my_thread)
{
    PAS_UNUSED_PARAM(my_thread);
    return PAS_SYSTEM_PAGE_SIZE;
}

void filc_native_zdump_stack(filc_thread* my_thread)
{
    filc_thread_dump_stack(my_thread, pas_log_stream);
}

struct stack_frame_description {
    const char* function_name;
    const char* filename;
    unsigned line;
    unsigned column;
    bool can_throw;
    bool can_catch;
    bool is_inline;
    const char* personality_function;
    const char* eh_data;
};

typedef struct stack_frame_description stack_frame_description;

static void check_stack_frame_description(
    filc_ptr stack_frame_description_ptr, filc_access_kind access_kind)
{
    filc_check_access(
        stack_frame_description_ptr, sizeof(struct stack_frame_description), access_kind);
}

void filc_native_zstack_scan(filc_thread* my_thread, filc_ptr callback_ptr, filc_ptr arg_ptr)
{
    filc_frame* my_frame = my_thread->top_frame;
    PAS_ASSERT(my_frame->origin);
    PAS_ASSERT(!strcmp(
                   filc_origin_node_as_function_origin(my_frame->origin->origin_node)->base.function,
                   "zstack_scan"));
    PAS_ASSERT(!strcmp(
                   filc_origin_node_as_function_origin(my_frame->origin->origin_node)->base.filename,
                   "<runtime>"));
    PAS_ASSERT(my_frame->parent);

    filc_frame* first_frame = my_frame->parent;
    filc_frame* current_frame;
    for (current_frame = first_frame; current_frame; current_frame = current_frame->parent) {
        const filc_origin* outer_origin = current_frame->origin;
        PAS_ASSERT(outer_origin);
        for (const filc_origin* origin = outer_origin;
             origin;
             origin = filc_origin_next_inline(origin)) {
            bool is_inline = filc_origin_node_is_inline_frame(origin->origin_node);
            filc_ptr description_ptr = filc_ptr_create_with_object(
                my_thread, filc_allocate(my_thread, sizeof(stack_frame_description)));
            check_stack_frame_description(description_ptr, filc_write_access);
            stack_frame_description* description =
                (stack_frame_description*)filc_ptr_ptr(description_ptr);
            filc_store_ptr_at(my_thread, description_ptr, &description->function_name,
                              filc_strdup(my_thread, origin->origin_node->function));
            filc_store_ptr_at(my_thread, description_ptr, &description->filename,
                              filc_strdup(my_thread, origin->origin_node->filename));
            description->line = origin->line;
            description->column = origin->column;
            description->is_inline = is_inline;
            if (is_inline) {
                description->can_throw = false;
                description->can_catch = false;
                filc_store_ptr_at(my_thread, description_ptr, &description->personality_function,
                                  filc_ptr_forge_null());
                filc_store_ptr_at(my_thread, description_ptr, &description->eh_data,
                                  filc_ptr_forge_null());
            } else {
                const filc_function_origin* function_origin =
                    filc_origin_node_as_function_origin(origin->origin_node);
                description->can_throw = function_origin->can_throw;
                description->can_catch = function_origin->can_catch;
                filc_ptr personality_function;
                bool has_personality;
                if (function_origin->personality_getter) {
                    has_personality = true;
                    personality_function = function_origin->personality_getter(my_thread, NULL);
                } else {
                    has_personality = false;
                    personality_function = filc_ptr_forge_null();
                }
                filc_store_ptr_at(my_thread, description_ptr, &description->personality_function,
                                  personality_function);
                filc_ptr eh_data;
                filc_origin_with_eh* origin_with_eh = (filc_origin_with_eh*)outer_origin;
                if (has_personality && origin_with_eh->eh_data_getter)
                    eh_data = origin_with_eh->eh_data_getter(my_thread, NULL);
                else
                    eh_data = filc_ptr_forge_null();
                filc_store_ptr_at(my_thread, description_ptr, &description->eh_data, eh_data);
            }

            if (!filc_call_user_bool_ptr_ptr(my_thread, callback_ptr, description_ptr, arg_ptr))
                return;
        }
    }
}

enum unwind_reason_code {
    unwind_reason_none = 0,
    unwind_reason_ok = 0,
    unwind_reason_foreign_exception_caught = 1,
    unwind_reason_fatal_phase2_error = 2,
    unwind_reason_fatal_phase1_error = 3,
    unwind_reason_normal_stop = 4,
    unwind_reason_end_of_stack = 5,
    unwind_reason_handler_found = 6,
    unwind_reason_install_context = 7,
    unwind_reason_continue_unwind = 8,
};

typedef enum unwind_reason_code unwind_reason_code;

enum unwind_action {
    unwind_action_search_phase = 1,
    unwind_action_cleanup_phase = 2,
    unwind_action_handler_frame = 4,
    unwind_action_force_unwind = 8,
    unwind_action_end_of_stack = 16
};

typedef enum unwind_action unwind_action;

struct unwind_context {
    const void* language_specific_data;
    unsigned long frame_address;
    void* registers[FILC_NUM_UNWIND_REGISTERS];
};

typedef struct unwind_context unwind_context;

static void check_unwind_context(filc_ptr unwind_context_ptr, filc_access_kind access_kind)
{
    filc_check_access(unwind_context_ptr, sizeof(unwind_context), access_kind);
}

typedef unsigned long long unwind_exception_class;

struct unwind_exception {
    unwind_exception_class exception_class;
    filc_function* exception_cleanup;
};

typedef struct unwind_exception unwind_exception;

static void check_unwind_exception(filc_ptr unwind_exception_ptr, filc_access_kind access_kind)
{
    filc_check_access(unwind_exception_ptr, sizeof(unwind_exception), access_kind);
}

#define EH_VERSION 1

static unwind_reason_code call_personality(
    filc_thread* my_thread, filc_frame* current_frame, unwind_action actions,
    filc_ptr exception_object_ptr, filc_ptr context_ptr)
{
    check_unwind_context(context_ptr, filc_write_access);
    unwind_context* context = (unwind_context*)filc_ptr_ptr(context_ptr);

    filc_origin_with_eh* origin_with_eh = (filc_origin_with_eh*)current_frame->origin;
    pizlonated_getter eh_data_getter = origin_with_eh->eh_data_getter;
    filc_ptr eh_data;
    if (eh_data_getter)
        eh_data = eh_data_getter(my_thread, NULL);
    else
        eh_data = filc_ptr_forge_null();
    filc_store_ptr_at(my_thread, context_ptr, &context->language_specific_data, eh_data);
    context->frame_address = (unsigned long)current_frame;
    
    check_unwind_exception(exception_object_ptr, filc_read_access);
    unwind_exception* exception_object = (unwind_exception*)filc_ptr_ptr(exception_object_ptr);
    unwind_exception_class exception_class = exception_object->exception_class;

    filc_ptr personality_ptr =
        filc_origin_get_function_origin(current_frame->origin)->personality_getter(my_thread, NULL);
    filc_thread_track_object(my_thread, filc_ptr_object(personality_ptr));

    return (unwind_reason_code)filc_call_user_eh_personality(
        my_thread, personality_ptr, EH_VERSION, actions, exception_class, exception_object_ptr,
        context_ptr);
}

filc_exception_and_int filc_native__Unwind_RaiseException(
    filc_thread* my_thread, filc_ptr exception_object_ptr)
{
    if (filc_dump_exceptions) {
        pas_log("[%d] Raising exception!\n", getpid());
        filc_thread_dump_stack(my_thread, pas_log_stream);
    }
    
    filc_ptr context_ptr = filc_ptr_create_with_object(
        my_thread, filc_allocate(my_thread, sizeof(unwind_context)));

    filc_frame* my_frame = my_thread->top_frame;
    PAS_ASSERT(my_frame->origin);
    PAS_ASSERT(!strcmp(
                   filc_origin_node_as_function_origin(my_frame->origin->origin_node)->base.function,
                   "_Unwind_RaiseException"));
    PAS_ASSERT(!strcmp(
                   filc_origin_node_as_function_origin(my_frame->origin->origin_node)->base.filename,
                   "<runtime>"));
    PAS_ASSERT(my_frame->parent);

    filc_frame* first_frame = my_frame->parent;
    filc_frame* current_frame;

    my_thread->is_force_unwinding = false;

    /* Phase 1 */
    for (current_frame = first_frame; current_frame; current_frame = current_frame->parent) {
        PAS_ASSERT(current_frame->origin);
        const filc_function_origin* function_origin =
            filc_origin_get_function_origin(current_frame->origin);
        
        if (!function_origin->can_catch)
            return filc_exception_and_int_with_int(unwind_reason_fatal_phase1_error);

        if (!function_origin->personality_getter) {
            if (!function_origin->can_throw)
                return filc_exception_and_int_with_int(unwind_reason_fatal_phase1_error);
            continue;
        }

        unwind_reason_code personality_result = call_personality(
            my_thread, current_frame, unwind_action_search_phase, exception_object_ptr, context_ptr);
        if (personality_result == unwind_reason_handler_found) {
            my_thread->found_frame_for_unwind = current_frame;
            filc_flight_ptr_store(my_thread, &my_thread->unwind_context_ptr, context_ptr);
            filc_flight_ptr_store(my_thread, &my_thread->exception_object_ptr, exception_object_ptr);
            /* This triggers phase 2. */
            return filc_exception_and_int_with_exception();
        }

        if (personality_result == unwind_reason_continue_unwind && function_origin->can_throw)
            continue;

        return filc_exception_and_int_with_int(unwind_reason_fatal_phase1_error);
    }

    return filc_exception_and_int_with_int(unwind_reason_end_of_stack);
}

static void forced_unwind(filc_thread* my_thread, filc_ptr context_ptr, filc_ptr exception_object_ptr,
                          filc_frame* current_frame)
{
    PAS_ASSERT(my_thread->is_force_unwinding);
    PAS_ASSERT(!filc_ptr_is_totally_null(my_thread->force_stop_callback));
    PAS_ASSERT(current_frame);
    
    for (;;) {
        current_frame = current_frame->parent;
        
        const filc_function_origin* function_origin = NULL;
        if (current_frame) {
            PAS_ASSERT(current_frame->origin);
            function_origin = filc_origin_get_function_origin(current_frame->origin);
            
            FILC_CHECK(
                function_origin->can_catch,
                NULL,
                "encountered function %s: %s that cannot catch during forced unwind.",
                function_origin->base.filename, function_origin->base.function);
        }

        check_unwind_context(context_ptr, filc_write_access);
        unwind_context* context = (unwind_context*)filc_ptr_ptr(context_ptr);
        
        filc_ptr eh_data = filc_ptr_forge_null();
        if (current_frame && function_origin->personality_getter) {
            filc_origin_with_eh* origin_with_eh = (filc_origin_with_eh*)current_frame->origin;
            pizlonated_getter eh_data_getter = origin_with_eh->eh_data_getter;
            if (eh_data_getter)
                eh_data = eh_data_getter(my_thread, NULL);
        }
        filc_store_ptr_at(my_thread, context_ptr, &context->language_specific_data, eh_data);
        context->frame_address = (unsigned long)current_frame;
        
        check_unwind_exception(exception_object_ptr, filc_read_access);
        unwind_exception* exception_object = (unwind_exception*)filc_ptr_ptr(exception_object_ptr);
        unwind_exception_class exception_class = exception_object->exception_class;

        unwind_action actions = (unwind_action)(unwind_action_force_unwind | unwind_action_cleanup_phase);
        if (!current_frame)
            actions = (unwind_action)(actions | unwind_action_end_of_stack);
        
        unwind_reason_code stop_result = (unwind_reason_code)filc_call_user_eh_stop_fn(
            my_thread, filc_flight_ptr_load(my_thread, &my_thread->force_stop_callback), EH_VERSION,
            actions, exception_class, exception_object_ptr, context_ptr,
            filc_flight_ptr_load(my_thread, &my_thread->force_stop_arg_ptr));
        FILC_CHECK(
            stop_result == unwind_reason_none,
            NULL,
            "stop function returned result %d instead of unwind_reason_none during forced "
            "unwind.",
            stop_result);
        FILC_CHECK(
            current_frame,
            NULL,
            "stop function returned even though we've reached the end of the stack.");

        if (function_origin->personality_getter) {
            unwind_reason_code personality_result = call_personality(
                my_thread, current_frame, actions, exception_object_ptr, context_ptr);
            if (personality_result == unwind_reason_install_context) {
                my_thread->found_frame_for_unwind = current_frame;
                filc_flight_ptr_store(my_thread, &my_thread->unwind_context_ptr, context_ptr);
                filc_flight_ptr_store(my_thread, &my_thread->exception_object_ptr,
                                      exception_object_ptr);
                /* This causes the landing pads to transport us to found_frame_for_unwind. */
                return;
            }
            
            FILC_CHECK(
                personality_result == unwind_reason_continue_unwind,
                NULL,
                "personality function returned result %d for %s: %s instead of either "
                "unwind_reason_install_context or unwind_reason_continue_unwind during forced "
                "unwinding.", personality_result, function_origin->base.filename,
                function_origin->base.function);
        }
    }
}

filc_exception_and_int filc_native__Unwind_ForcedUnwind(filc_thread* my_thread,
                                                        filc_ptr exception_object_ptr,
                                                        filc_ptr stop_callback_ptr,
                                                        filc_ptr stop_arg_ptr)
{
    filc_ptr context_ptr = filc_ptr_create_with_object(
        my_thread, filc_allocate(my_thread, sizeof(unwind_context)));

    filc_frame* my_frame = my_thread->top_frame;
    PAS_ASSERT(my_frame->origin);
    PAS_ASSERT(!strcmp(
                   filc_origin_node_as_function_origin(my_frame->origin->origin_node)->base.function,
                   "_Unwind_ForcedUnwind"));
    PAS_ASSERT(!strcmp(
                   filc_origin_node_as_function_origin(my_frame->origin->origin_node)->base.filename,
                   "<runtime>"));
    PAS_ASSERT(my_frame->parent);

    my_thread->is_force_unwinding = true;
    filc_check_function_call(stop_callback_ptr);
    filc_flight_ptr_store(my_thread, &my_thread->force_stop_callback, stop_callback_ptr);
    filc_flight_ptr_store(my_thread, &my_thread->force_stop_arg_ptr, stop_arg_ptr);
    forced_unwind(my_thread, context_ptr, exception_object_ptr, my_frame);
    return filc_exception_and_int_with_exception();
}

static bool landing_pad_impl(filc_thread* my_thread, filc_ptr context_ptr,
                             filc_ptr exception_object_ptr, filc_frame* found_frame,
                             filc_frame* current_frame)
{
    static const bool verbose = false;
    
    /* Middle of Phase 2 */
    
    PAS_ASSERT(current_frame->origin);

    /* If the frame didn't support catching, then we wouldn't have gotten here. Only frames that
       support unwinding call landing_pads. */
    const filc_function_origin* function_origin =
        filc_origin_get_function_origin(current_frame->origin);
    PAS_ASSERT(function_origin->can_catch);

    if (my_thread->is_force_unwinding) {
        if (current_frame != found_frame)
            return false;
        my_thread->found_frame_for_unwind = NULL;
    } else {
        if (!function_origin->personality_getter)
            return false;
        
        unwind_action action = unwind_action_cleanup_phase;
        if (current_frame == found_frame)
            action = (unwind_action)(unwind_action_cleanup_phase | unwind_action_handler_frame);
        
        unwind_reason_code personality_result = call_personality(
            my_thread, current_frame, action, exception_object_ptr, context_ptr);
        if (personality_result == unwind_reason_continue_unwind)
            return false;
        
        FILC_CHECK(
            personality_result == unwind_reason_install_context,
            NULL,
            "personality function returned neither continue_unwind nor install_context.");
    }

    check_unwind_context(context_ptr, filc_write_access);
    unwind_context* context = (unwind_context*)filc_ptr_ptr(context_ptr);
    unsigned index;
    for (index = FILC_NUM_UNWIND_REGISTERS; index--;) {
        PAS_ASSERT(filc_ptr_is_totally_null(my_thread->unwind_registers[index]));
        filc_flight_ptr_store(
            my_thread, my_thread->unwind_registers + index,
            filc_load_ptr_at(my_thread, context_ptr, context->registers + index));
        if (verbose) {
            pas_log("Unwind register %u: ", index);
            filc_ptr_dump(my_thread->unwind_registers[index], pas_log_stream);
            pas_log("\n");
        }
    }

    return true;
}

bool filc_landing_pad(filc_thread* my_thread)
{
    filc_frame* current_frame = my_thread->top_frame;
    PAS_ASSERT(current_frame);

    FILC_DEFINE_FRAME("landing_pad");
    filc_push_frame(my_thread, frame);
    PAS_ASSERT(current_frame == frame->parent);

    filc_native_frame native_frame;
    filc_push_native_frame(my_thread, &native_frame);

    filc_ptr context_ptr = filc_flight_ptr_load(my_thread, &my_thread->unwind_context_ptr);
    filc_ptr exception_object_ptr = filc_flight_ptr_load(my_thread, &my_thread->exception_object_ptr);
    filc_frame* found_frame = my_thread->found_frame_for_unwind;

    bool result = landing_pad_impl(
        my_thread, context_ptr, exception_object_ptr, found_frame, current_frame);
    /* Super important that between here and the return, we do NOT pollcheck or exit. Otherwise, the
       GC will miss the unwind_registers. */
    if (!result) {
        FILC_CHECK(
            current_frame != found_frame,
            NULL,
            "personality function told us to continue phase2 unwinding past the frame found in phase1.");
        const filc_function_origin* function_origin =
            filc_origin_get_function_origin(current_frame->origin);
        PAS_ASSERT(function_origin->can_catch);
        FILC_CHECK(
            function_origin->can_throw || my_thread->is_force_unwinding,
            NULL,
            "cannot unwind from landing pad, function claims not to throw and we aren't force "
            "unwinding.");
        FILC_CHECK(
            current_frame->parent,
            NULL,
            "cannot unwind from landing pad, reached end of stack.");
        FILC_CHECK(
            filc_origin_get_function_origin(current_frame->parent->origin)->can_catch,
            NULL,
            "cannot unwind from landing pad, parent frame doesn't support catching.");
    }

    filc_pop_native_frame(my_thread, &native_frame);
    filc_pop_frame(my_thread, frame);

    return result;
}

void filc_resume_unwind(filc_thread* my_thread, const filc_origin *passed_origin)
{
    filc_frame* current_frame = my_thread->top_frame;

    /* The compiler always passes non-NULL, but I'm going to keep following the convention that
       runtime functions that taken an origin can take NULL to indicate that the origin has
       already been set. */
    if (passed_origin)
        current_frame->origin = passed_origin;

    /* The frame has to have an origin (maybe because we set it). */
    PAS_ASSERT(current_frame->origin);

    /* NOTE: We cannot assert that the origin catches, because the origin corresponds to the
       resume instruction. The resume instruction doesn't "catch". */

    FILC_CHECK(
        filc_origin_get_function_origin(current_frame->origin)->can_throw
        || my_thread->is_force_unwinding,
        NULL,
        "cannot resume unwinding, current frame claims not to throw and we aren't force unwinding.");
    FILC_CHECK(
        current_frame->parent,
        NULL,
        "cannot resume unwinding, reached end of stack.");
    FILC_CHECK(
        filc_origin_get_function_origin(current_frame->parent->origin)->can_catch,
        NULL,
        "cannot resume unwinding, parent frame doesn't support catching.");

    FILC_CHECK(
        current_frame != my_thread->found_frame_for_unwind,
        NULL,
        "cannot resume unwinding from frame that was found in search phase.");

    if (!my_thread->is_force_unwinding) {
        PAS_ASSERT(my_thread->found_frame_for_unwind);
        return;
    }

    if (my_thread->found_frame_for_unwind)
        return;

    /* We had consumed the found frame in the landing pad, and now it's time to continue the
       forced unwind. */
    FILC_DEFINE_FRAME("resume_unwind");
    filc_push_frame(my_thread, frame);
    PAS_ASSERT(current_frame == frame->parent);

    filc_native_frame native_frame;
    filc_push_native_frame(my_thread, &native_frame);

    filc_ptr context_ptr = filc_flight_ptr_load(my_thread, &my_thread->unwind_context_ptr);
    filc_ptr exception_object_ptr = filc_flight_ptr_load(my_thread, &my_thread->exception_object_ptr);
    forced_unwind(my_thread, context_ptr, exception_object_ptr, current_frame);

    filc_pop_native_frame(my_thread, &native_frame);
    filc_pop_frame(my_thread, frame);
}

#ifdef __x86_64__

void __cpu_indicator_init(void);

struct __processor_model {
    unsigned __cpu_vendor;
    unsigned __cpu_type;
    unsigned __cpu_subtype;
    unsigned __cpu_features;
};

extern struct __processor_model __cpu_model;
extern unsigned __cpu_features2;

static struct {
    filc_object object;
    struct __processor_model payload;
} cpu_model_global_object;

static struct {
    filc_object object;
    unsigned payload;
    unsigned padding;
} cpu_features2_global_object;

static void add_cpu_indicator_globals(void)
{
    PAS_ASSERT(pas_is_aligned(sizeof(cpu_model_global_object), FILC_WORD_SIZE));
    pas_zero_memory(&cpu_model_global_object, sizeof(cpu_model_global_object));
    cpu_model_global_object.object.upper = &cpu_model_global_object + 1;
    cpu_model_global_object.object.aux = filc_aux_create(FILC_OBJECT_FLAG_GLOBAL, NULL);
    filc_object_array_push(&filc_global_variable_roots, &cpu_model_global_object.object);

    PAS_ASSERT(pas_is_aligned(sizeof(cpu_features2_global_object), FILC_WORD_SIZE));
    pas_zero_memory(&cpu_features2_global_object, sizeof(cpu_features2_global_object));
    cpu_features2_global_object.object.upper = &cpu_features2_global_object + 1;
    cpu_features2_global_object.object.aux = filc_aux_create(FILC_OBJECT_FLAG_GLOBAL, NULL);
    filc_object_array_push(&filc_global_variable_roots, &cpu_features2_global_object.object);
}

void filc_native___cpu_indicator_init(filc_thread* my_thread)
{
    PAS_UNUSED_PARAM(my_thread);
    __cpu_indicator_init();
    cpu_model_global_object.payload = __cpu_model;
    cpu_features2_global_object.payload = __cpu_features2;
}

filc_ptr pizlonated___cpu_model(filc_thread* my_thread, const filc_origin* passed_origin)
{
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(passed_origin);
    return filc_ptr_create_with_object_and_manual_tracking(&cpu_model_global_object.object);
}

filc_ptr pizlonated___cpu_features2(filc_thread* my_thread, const filc_origin* passed_origin)
{
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(passed_origin);
    return filc_ptr_create_with_object_and_manual_tracking(&cpu_features2_global_object.object);
}

#endif

static bool setjmp_saves_sigmask = false;

filc_jmp_buf* filc_jmp_buf_recreate(filc_thread* my_thread, filc_jmp_buf** jmp_buf_ptr,
                                    filc_jmp_buf_kind kind, int value)
{
    static const bool verbose = false;
    
    PAS_ASSERT(kind == filc_jmp_buf_setjmp ||
               kind == filc_jmp_buf__setjmp ||
               kind == filc_jmp_buf_sigsetjmp);

    filc_frame* frame = my_thread->top_frame;
    PAS_ASSERT(frame->origin);
    const filc_function_origin* function_origin = filc_origin_get_function_origin(frame->origin);
    PAS_ASSERT(function_origin);
    PAS_ASSERT(function_origin->base.num_lowers_ish < UINT_MAX);
    PAS_ASSERT(!function_origin->num_stack_auxes); /* We currently don't support the nonescaping
                                                      alloca optimization for functions that do
                                                      setjmp, yet. */
    filc_jmp_buf* result;
    if (*jmp_buf_ptr) {
        /* Every time a static occurrence of a setjmp within a frame reexecutes, we overwrite the
           previous jmp_buf. This ensures that we never jump back in time in a loop, which in turn
           avoids all kinds of issues:
           
           - State in callee saves travels back in time while state in spills does not, leading to
             possible miscompiles.
           - State in lowers travels back in time due to lowers restoration, but spilled lowers do
             not, leading to GC root issues. */
        
        result = *jmp_buf_ptr;
        PAS_ASSERT(result->kind == kind);
        PAS_ASSERT(result->saved_top_frame == frame);
        PAS_ASSERT(result->saved_top_native_frame == my_thread->top_native_frame);
        PAS_ASSERT(result->saved_allocation_roots_size == my_thread->allocation_roots.size);
        PAS_ASSERT(result->num_lowers == function_origin->base.num_lowers_ish);
    } else {
        result = (filc_jmp_buf*)filc_object_special_payload_with_manual_tracking(
            filc_allocate_special(my_thread,
                                  filc_add_size(
                                      PAS_OFFSETOF(filc_jmp_buf, lowers),
                                      filc_mul_size(function_origin->base.num_lowers_ish,
                                                    sizeof(void*))),
                                  1,
                                  FILC_SPECIAL_TYPE_JMP_BUF));
        *jmp_buf_ptr = result;
        result->kind = kind; /* We save the kind because it lets us do a safety check, but that check
                                isn't needed for memory safety, so we could drop it. */
        result->saved_top_frame = frame;
        /* NOTE: We could possibly do more stuff to track the state of the top native frame, but we
           don't, because frames that create native frames don't setjmp. Basically, native code
           doesn't setjmp. */
        filc_native_frame_assert_locked(my_thread->top_native_frame);
        result->saved_top_native_frame = my_thread->top_native_frame;
        result->saved_allocation_roots_size = my_thread->allocation_roots.size;
        result->num_lowers = function_origin->base.num_lowers_ish;
    }
    
    result->saved_special_signal_deferral_depth = my_thread->special_signal_deferral_depth;
    size_t index;
    for (index = function_origin->base.num_lowers_ish; index--;) {
        filc_store_barrier(my_thread, filc_object_for_lower(frame->lowers[index]));
        result->lowers[index] = frame->lowers[index];
    }

    PAS_ASSERT(
        result->num_lowers ==
        filc_origin_get_function_origin(result->saved_top_frame->origin)->base.num_lowers_ish);

    if ((kind == filc_jmp_buf_sigsetjmp && value) ||
        (kind == filc_jmp_buf_setjmp && setjmp_saves_sigmask)) {
        PAS_ASSERT(!pthread_sigmask(0, NULL, &result->sigmask));
        result->did_save_sigmask = true;
    }

    if (verbose) {
        pas_log("[%d] doing setjmp with jmp_buf = %p\n", getpid(), result);
        filc_thread_dump_stack(my_thread, pas_log_stream);
    }

    return result;
}

void filc_native_zlongjmp(filc_thread* my_thread, filc_ptr jmp_buf_ptr, int value)
{
    static const bool verbose = false;

    filc_check_access_special(jmp_buf_ptr, FILC_SPECIAL_TYPE_JMP_BUF);
    filc_jmp_buf* jmp_buf = (filc_jmp_buf*)filc_ptr_ptr(jmp_buf_ptr);

    if (verbose) {
        pas_log("[%d] attempting to longjmp to jmp_buf = %p\n", getpid(), jmp_buf);
        filc_thread_dump_stack(my_thread, pas_log_stream);
    }
    
    PAS_ASSERT(jmp_buf->kind == filc_jmp_buf_setjmp ||
               jmp_buf->kind == filc_jmp_buf__setjmp ||
               jmp_buf->kind == filc_jmp_buf_sigsetjmp);
    
    filc_frame* current_frame;
    bool found_frame = false;
    for (current_frame = my_thread->top_frame;
         current_frame && !found_frame;
         current_frame = current_frame->parent) {
        PAS_ASSERT(current_frame->origin);
        const filc_function_origin* function_origin =
            filc_origin_get_function_origin(current_frame->origin);
        PAS_ASSERT(function_origin);
        PAS_ASSERT(function_origin->base.num_lowers_ish < UINT_MAX);
        PAS_ASSERT(function_origin->num_setjmps <= function_origin->base.num_lowers_ish);
        unsigned index;
        for (index = function_origin->num_setjmps; index-- && !found_frame;) {
            unsigned lower_index = function_origin->base.num_lowers_ish - 1 - index;
            PAS_ASSERT(lower_index < function_origin->base.num_lowers_ish);
            if (jmp_buf == current_frame->lowers[lower_index]) {
                PAS_ASSERT(current_frame == jmp_buf->saved_top_frame);
                found_frame = true;
                break;
            }
        }
    }

    FILC_CHECK(
        found_frame,
        NULL,
        "cannot longjmp unless the setjmp destination is on the stack.");

    while (my_thread->top_frame != jmp_buf->saved_top_frame)
        filc_pop_frame(my_thread, my_thread->top_frame);
    while (my_thread->top_native_frame != jmp_buf->saved_top_native_frame) {
        if (my_thread->top_native_frame->locked)
            filc_unlock_top_native_frame(my_thread);
        filc_pop_native_frame(my_thread, my_thread->top_native_frame);
    }
    my_thread->allocation_roots.size = jmp_buf->saved_allocation_roots_size;

    PAS_ASSERT(my_thread->top_frame == jmp_buf->saved_top_frame);
    const filc_function_origin* function_origin =
        filc_origin_get_function_origin(my_thread->top_frame->origin);
    PAS_ASSERT(function_origin->base.num_lowers_ish == jmp_buf->num_lowers);
    size_t index;
    for (index = jmp_buf->num_lowers; index--;) {
        if (filc_function_origin_lower_index_is_setjmp(function_origin, index)) {
            PAS_ASSERT(my_thread->top_frame->lowers[index] == jmp_buf->lowers[index] ||
                       !jmp_buf->lowers[index]);
            continue;
        }
        my_thread->top_frame->lowers[index] = jmp_buf->lowers[index];
    }

    PAS_ASSERT(my_thread->special_signal_deferral_depth
               >= jmp_buf->saved_special_signal_deferral_depth);
    my_thread->special_signal_deferral_depth = jmp_buf->saved_special_signal_deferral_depth;
    handle_special_signal_deferral_depth_decrease(my_thread);

    if (jmp_buf->did_save_sigmask)
        PAS_ASSERT(!pthread_sigmask(SIG_SETMASK, &jmp_buf->sigmask, NULL));
    
    _longjmp(jmp_buf->system_buf, value);
    PAS_ASSERT(!"Should not be reached");
}

filc_ptr filc_native_zget_jmp_buf_impl_frame(filc_thread* my_thread, filc_ptr jmp_buf_ptr)
{
    PAS_UNUSED_PARAM(my_thread);
    filc_check_access_special(jmp_buf_ptr, FILC_SPECIAL_TYPE_JMP_BUF);
    filc_jmp_buf* jmp_buf = (filc_jmp_buf*)filc_ptr_ptr(jmp_buf_ptr);
    return filc_ptr_forge_invalid(jmp_buf->saved_top_frame);
}

void filc_native_zmake_setjmp_save_sigmask(filc_thread* my_thread, bool save_sigmask)
{
    PAS_UNUSED_PARAM(my_thread);
    setjmp_saves_sigmask = save_sigmask;
}

#if FILC_HAS_FIBER_CONTEXT
filc_ptr filc_native_zfiber_context_new(filc_thread* my_thread)
{
    filc_fiber_context* result = (filc_fiber_context*)
        filc_object_special_payload_with_manual_tracking(
            filc_allocate_special(my_thread,
                                  sizeof(filc_fiber_context),
                                  1,
                                  FILC_SPECIAL_TYPE_FIBER_CONTEXT));

    pas_lock_construct(&result->lock);
    result->state = filc_fiber_context_uninitialized;
    filc_store_barrier(my_thread, filc_object_for_special_payload(my_thread));
    result->owning_thread = my_thread;
    filc_raw_ptr_array_construct(&result->allocation_roots);

    return filc_ptr_for_special_payload_with_manual_tracking(result);
}

static void destruct_native_frames(filc_fiber_context* fiber_context)
{
    filc_native_frame* native_frame;
    for (native_frame = fiber_context->top_native_frame;
         native_frame;
         native_frame = native_frame->parent)
        filc_native_frame_destruct(native_frame);
    fiber_context->top_native_frame = NULL;
}

void filc_fiber_context_destruct(filc_fiber_context* fiber_context)
{
    static const bool verbose = false;

    destruct_native_frames(fiber_context);

    filc_raw_ptr_array_destruct(&fiber_context->allocation_roots);

    filc_fiber_context* stack_owner = fiber_context;
    if (stack_owner->stack)
        PAS_ASSERT(!stack_owner->stack_owner);
    else if (stack_owner->stack_owner) {
        stack_owner = stack_owner->stack_owner;
        PAS_ASSERT(!stack_owner->stack_owner);
        PAS_ASSERT(stack_owner->stack);
    } else
        stack_owner = NULL;
    if (stack_owner) {
        pas_lock_lock(&stack_owner->lock);
        if (!--stack_owner->stack_ref_count) {
            if (verbose && stack_owner != fiber_context) {
                pas_log("destroying stack %p for stack_owner %p while destroying fiber_context %p\n",
                        stack_owner->stack, stack_owner, fiber_context);
            }
            bmalloc_deallocate(stack_owner->stack);
        }
        pas_lock_unlock(&stack_owner->lock);
    }
}

static bool filc_fiber_context_is_on_fiber_stack(filc_fiber_context* fiber_context)
{
    return fiber_context->stack || fiber_context->stack_owner;
}

void fiber_context_send_sigset_to_user(filc_fiber_context* fiber_context)
{
    filc_ptr sigset_ptr = filc_flight_ptr_load_with_manual_tracking(&fiber_context->bound_sigset_ptr);
    if (!filc_ptr_ptr(sigset_ptr))
        return;
    filc_check_user_sigset(sigset_ptr, filc_write_access);
    filc_to_user_sigset(&fiber_context->context.uc_sigmask, (sigset_t*)filc_ptr_ptr(sigset_ptr));
}

void fiber_context_receive_sigset_from_user(filc_fiber_context* fiber_context)
{
    filc_ptr sigset_ptr = filc_flight_ptr_load_with_manual_tracking(&fiber_context->bound_sigset_ptr);
    if (!filc_ptr_ptr(sigset_ptr))
        return;
    filc_check_user_sigset(sigset_ptr, filc_read_access);
    filc_from_user_sigset((sigset_t*)filc_ptr_ptr(sigset_ptr), &fiber_context->context.uc_sigmask);
}

void filc_native_zfiber_context_bind_sigset(filc_thread* my_thread, filc_ptr fiber_context_ptr,
                                            filc_ptr sigset_ptr)
{
    filc_check_access_special(fiber_context_ptr, FILC_SPECIAL_TYPE_FIBER_CONTEXT);

    filc_fiber_context* fiber_context = (filc_fiber_context*)filc_ptr_ptr(fiber_context_ptr);
    pas_lock_lock(&fiber_context->lock);
    filc_flight_ptr_store(my_thread, &fiber_context->bound_sigset_ptr, sigset_ptr);
    fiber_context_receive_sigset_from_user(fiber_context);
    pas_lock_unlock(&fiber_context->lock);
}

static void check_context_ownership(filc_thread* my_thread, filc_fiber_context* fiber_context)
{
    FILC_CHECK(
        fiber_context->owning_thread == my_thread,
        NULL,
        "cannot use a context that belongs to a different thread "
        "(to fiber context = %s, owning thread = %s, this thread = %s).",
        filc_object_to_new_string(filc_object_for_special_payload(fiber_context)),
        filc_object_to_new_string(filc_object_for_special_payload(fiber_context->owning_thread)),
        filc_object_to_new_string(filc_object_for_special_payload(my_thread)));
}

/* The context is about to describe the stack that we are running on, so it belongs to the current
   execution from now on, no matter which thread created it. */
static void take_context_ownership(filc_thread* my_thread, filc_fiber_context* fiber_context)
{
    filc_store_barrier(my_thread, filc_object_for_special_payload(my_thread));
    fiber_context->owning_thread = my_thread;
}

void filc_native_zfiber_context_getcontext(filc_thread* my_thread, filc_ptr fiber_context_ptr)
{
    filc_check_access_special(fiber_context_ptr, FILC_SPECIAL_TYPE_FIBER_CONTEXT);

    filc_fiber_context* fiber_context = (filc_fiber_context*)filc_ptr_ptr(fiber_context_ptr);
    pas_lock_lock(&fiber_context->lock);
    FILC_CHECK(
        fiber_context->state == filc_fiber_context_uninitialized,
        NULL,
        "cannot call getcontext more than once on the same context "
        "(fiber context ptr = %s, state = %s).",
        filc_ptr_to_new_string(fiber_context_ptr),
        filc_fiber_context_state_get_string(fiber_context->state));
    take_context_ownership(my_thread, fiber_context);
    PAS_ASSERT(!getcontext(&fiber_context->context));
    fiber_context->state = filc_fiber_context_after_getcontext;
    fiber_context_send_sigset_to_user(fiber_context);
    pas_lock_unlock(&fiber_context->lock);
}

static void check_target_context(filc_thread* my_thread, filc_fiber_context* fiber_context)
{
    FILC_CHECK(
        fiber_context->state == filc_fiber_context_runnable,
        NULL,
        "cannot switch to a context unless it's runnable "
        "(to fiber context = %s, state = %s).",
        filc_object_to_new_string(filc_object_for_special_payload(fiber_context)),
        filc_fiber_context_state_get_string(fiber_context->state));

    /* A context that was created with makecontext() has an execution of its own, so any thread can
       resume it.

       A context that describes the stack of a thread can only be resumed by that thread. The thread
       could exit and delete its stack at any time, and the frames on that stack refer to the
       execution of that thread. */
    if (fiber_context->owning_thread->is_fiber_exec)
        return;
    check_context_ownership(my_thread->carrier, fiber_context);
}

/* A signal can arrive after the stack pointer has been switched but before
   finish_switch_to_fiber_context() has run. signal_pizlonator() then compares an address on the new
   stack to the limit of the old one, which looks like a stack overflow if the new stack is at a lower
   address. So, use the lower one of the two limits during the switch. */
static void prepare_stack_limit_for_switch(filc_thread* my_thread,
                                           filc_fiber_context* to_fiber_context)
{
    if ((char*)to_fiber_context->stack_limit.stack_limit < (char*)my_thread->stack_limit)
        my_thread->stack_limit = to_fiber_context->stack_limit.stack_limit;
}

void filc_native_zfiber_context_setcontext(filc_thread* my_thread, filc_ptr fiber_context_ptr)
{
    filc_check_access_special(fiber_context_ptr, FILC_SPECIAL_TYPE_FIBER_CONTEXT);

    filc_fiber_context* fiber_context = (filc_fiber_context*)filc_ptr_ptr(fiber_context_ptr);
    pas_lock_lock(&fiber_context->lock);
    check_target_context(my_thread, fiber_context);
    /* We current leave the current context in a running state, which prevents it from ever being
       switched to. I think that's right. */
    my_thread->carrier->current_fiber_context = NULL;
    my_thread->carrier->switching_to_fiber_context = fiber_context;
    fiber_context_receive_sigset_from_user(fiber_context);
    prepare_stack_limit_for_switch(my_thread, fiber_context);
    setcontext(&fiber_context->context);
    PAS_ASSERT(!"Should not be reached");
}

/* The GC only stops the allocators of running executions, so a suspended execution must not have any
   allocators that are still allocating. Stopping them would make the first allocation of every size
   after each switch take the slow path. So, the new execution takes over the ones of the old
   execution. */
static void move_thread_allocators(filc_thread* old_exec, filc_thread* new_exec)
{
    unsigned index;
    for (index = FILC_THREAD_NUM_ALLOCATORS; index--;) {
        pas_local_allocator* old_allocator = filc_thread_allocator(old_exec, index);
        pas_local_allocator* new_allocator = filc_thread_allocator(new_exec, index);
        PAS_ASSERT(!new_allocator->page_ish);
        if (!old_allocator->page_ish)
            continue;

        /* Only primordial partials have pointers to local allocators, and Verse doesn't use them. */
        PAS_ASSERT(!old_allocator->is_stashing_alloc_bits);
        PAS_ASSERT(!old_allocator->scavenger_data.is_in_use);
        PAS_ASSERT(!new_allocator->scavenger_data.is_in_use);

        /* An allocator that isn't allocating doesn't have any alloc bits. */
        pas_local_allocator idle_allocator = *new_allocator;
        memcpy(new_allocator, old_allocator, FILC_THREAD_ALLOCATOR_SIZE);
        *old_allocator = idle_allocator;
    }
}

/* Makes new_exec the running execution of the carrier. The old execution can be resumed by another
   thread as soon as the lock of its fiber context is released. */
static void switch_exec(filc_thread* carrier, filc_thread* old_exec, filc_thread* new_exec)
{
    PAS_ASSERT(old_exec != new_exec);
    PAS_ASSERT(carrier->carrier == carrier);
    PAS_ASSERT(carrier->exec == old_exec);
    PAS_ASSERT(old_exec->carrier == carrier);
    PAS_ASSERT(filc_thread_is_entered(old_exec));
    PAS_ASSERT(!new_exec->state);
    PAS_ASSERT(new_exec == carrier || !new_exec->carrier);

    new_exec->carrier = carrier;
    new_exec->tid = carrier->tid;
    if (new_exec != carrier) {
        /* There is no native frame here, but only this thread changes the cookie of the carrier. */
        filc_flight_ptr_store(
            old_exec, &new_exec->cookie_ptr,
            filc_flight_ptr_load_with_manual_tracking(&carrier->cookie_ptr));
    }
    new_exec->state = FILC_THREAD_STATE_ENTERED;

    /* Signals that arrive from here on are recorded in the state of the new execution. */
    PAS_ASSERT(!pthread_setspecific(filc_thread_key, new_exec));

    /* Handshakes set flags in the state of carrier->exec while holding the carrier's lock. So, holding
       it lets us move the flags without losing any. */
    pas_system_mutex_lock(&carrier->lock);
    carrier->exec = new_exec;
    uint8_t flags;
    for (;;) {
        flags = old_exec->state;
        if (pas_compare_and_swap_uint8_weak(&old_exec->state, flags, 0))
            break;
    }
    PAS_ASSERT(flags & FILC_THREAD_STATE_ENTERED);
    if (new_exec->special_signal_deferral_depth) {
        if (flags & FILC_THREAD_STATE_DEFERRED_SIGNAL) {
            carrier->have_deferred_signal_special = true;
            flags &= ~FILC_THREAD_STATE_DEFERRED_SIGNAL;
        }
    } else if (carrier->have_deferred_signal_special) {
        carrier->have_deferred_signal_special = false;
        flags |= FILC_THREAD_STATE_DEFERRED_SIGNAL;
    }
    for (;;) {
        uint8_t old_state = new_exec->state;
        if (pas_compare_and_swap_uint8_weak(&new_exec->state, old_state, old_state | flags))
            break;
    }
    pas_system_mutex_unlock(&carrier->lock);

    move_thread_allocators(old_exec, new_exec);
    if (old_exec != carrier)
        old_exec->carrier = NULL;
}

static filc_thread* finish_switch_to_fiber_context(void)
{
    filc_thread* old_exec = filc_get_my_thread();
    PAS_ASSERT(filc_thread_is_entered(old_exec));
    filc_thread* carrier = old_exec->carrier;
    PAS_ASSERT(carrier->exec == old_exec);

    filc_fiber_context* fiber_context = carrier->switching_to_fiber_context;
    PAS_ASSERT(fiber_context);
    carrier->switching_to_fiber_context = NULL;
    
    PAS_ASSERT(fiber_context->state == filc_fiber_context_runnable);

    if (filc_current_marking_state && fiber_context->is_grey) {
        /* The fiber was suspended during this marking phase, possibly by a thread that has not
           acknowledged the current handshake yet. If we already did, then nobody would scan the roots
           of the fiber anymore. So, do it now. The other thread needs the lock of the context to
           acknowledge, so the GC cannot terminate before it sees what we donate here. */
        filc_mark_stack mark_stack;
        filc_mark_stack_construct(&mark_stack);
        filc_fiber_context_mark_saved_state_holding_lock(fiber_context, FUGC_MARKER, &mark_stack);
        if (filc_mark_stack_num_objects(&mark_stack))
            fugc_donate(&mark_stack);
        filc_mark_stack_destruct(&mark_stack);
    }

    filc_thread* my_thread = fiber_context->owning_thread;
    fiber_context->state = filc_fiber_context_running;
    my_thread->top_frame = fiber_context->top_frame;
    fiber_context->top_frame = NULL;
    my_thread->top_native_frame = fiber_context->top_native_frame;
    fiber_context->top_native_frame = NULL;
    filc_raw_ptr_array_destruct(&my_thread->allocation_roots);
    my_thread->allocation_roots = fiber_context->allocation_roots;
    filc_raw_ptr_array_construct(&fiber_context->allocation_roots);
    my_thread->special_signal_deferral_depth = fiber_context->special_signal_deferral_depth;
    fiber_context->special_signal_deferral_depth = 0;
    my_thread->stack_limit = fiber_context->stack_limit.stack_limit;
    my_thread->stack_top = fiber_context->stack_limit.stack_top;
    if (my_thread != old_exec) {
        /* swapcontext() has moved these to the old context already, but setcontext() abandons them. */
        old_exec->top_frame = NULL;
        old_exec->top_native_frame = NULL;
        old_exec->allocation_roots.size = 0;
        switch_exec(carrier, old_exec, my_thread);
    }
    if (carrier->current_fiber_context) {
        fiber_context_send_sigset_to_user(carrier->current_fiber_context);
        pas_lock_unlock(&carrier->current_fiber_context->lock);
    }
    carrier->current_fiber_context = fiber_context;
    if (carrier->native_stack_fiber_context == fiber_context)
        carrier->native_stack_fiber_context = NULL;
    pas_lock_unlock(&fiber_context->lock);

    return my_thread;
}

static void start_fiber_context(void)
{
    filc_thread* my_thread = finish_switch_to_fiber_context();

    PAS_ASSERT(!my_thread->top_frame);
    PAS_ASSERT(!my_thread->top_native_frame);
    PAS_ASSERT(my_thread->carrier->current_fiber_context);
    filc_fiber_context* fiber_context = my_thread->carrier->current_fiber_context;

    FILC_DEFINE_CATCHING_FRAME("start_fiber_context");
    filc_push_frame(my_thread, frame);

    filc_native_frame native_frame;
    filc_push_native_frame(my_thread, &native_frame);

    filc_ptr closure_ptr = filc_flight_ptr_load(my_thread, &fiber_context->closure_ptr);
    filc_flight_ptr_store(my_thread, &fiber_context->closure_ptr, filc_ptr_forge_null());

    filc_exception_and_void result = filc_call_user_fiber_context_main(my_thread, closure_ptr);
    if (result.has_exception)
        filc_user_panic(NULL, "unexpected exception thrown from fiber context main.");

    filc_user_panic(NULL, "unexpected return from fiber context main.");
}

void filc_native_zfiber_context_makecontext(filc_thread* my_thread, filc_ptr fiber_context_ptr,
                                            size_t passed_stack_size, filc_ptr closure_ptr)
{
    filc_check_access_special(fiber_context_ptr, FILC_SPECIAL_TYPE_FIBER_CONTEXT);

    filc_fiber_context* fiber_context = (filc_fiber_context*)filc_ptr_ptr(fiber_context_ptr);
    filc_thread* exec = fiber_exec_create(my_thread);
    pas_lock_lock(&fiber_context->lock);
    FILC_CHECK(
        fiber_context->state == filc_fiber_context_after_getcontext,
        NULL,
        "cannot call makecontext except right after getcontext on the same context "
        "(fiber context ptr = %s, state = %s).",
        filc_ptr_to_new_string(fiber_context_ptr),
        filc_fiber_context_state_get_string(fiber_context->state));
    filc_store_barrier(my_thread, filc_object_for_special_payload(exec));
    fiber_context->owning_thread = exec;
    size_t stack_size = passed_stack_size + stack_slack;
    FILC_CHECK(
        stack_size > stack_slack,
        NULL,
        "invalid stack_size in call to makecontext (passed stack_size = %zu).",
        passed_stack_size);
    fiber_context->stack = bmalloc_allocate(stack_size);
    fiber_context->stack_ref_count = 1;
    fiber_context->stack_limit = compute_stack_limit_for_stack_and_size(fiber_context->stack,
                                                                        stack_size);
    fiber_context->context.uc_stack.ss_sp = fiber_context->stack;
    fiber_context->context.uc_stack.ss_size = stack_size;
    /* I don't know if makecontext uses or sets the sigset, but let's just pretend that it does to
       be sure. */
    fiber_context_receive_sigset_from_user(fiber_context);
    makecontext(&fiber_context->context, start_fiber_context, 0);
    fiber_context_send_sigset_to_user(fiber_context);
    filc_flight_ptr_store(my_thread, &fiber_context->closure_ptr, closure_ptr);
    fiber_context->state = filc_fiber_context_runnable;
    pas_lock_unlock(&fiber_context->lock);
}

void filc_native_zfiber_context_swapcontext(filc_thread* my_thread, filc_ptr from_fiber_context_ptr,
                                            filc_ptr to_fiber_context_ptr)
{
    filc_check_access_special(from_fiber_context_ptr, FILC_SPECIAL_TYPE_FIBER_CONTEXT);
    filc_check_access_special(to_fiber_context_ptr, FILC_SPECIAL_TYPE_FIBER_CONTEXT);

    filc_fiber_context* from_fiber_context =
        (filc_fiber_context*)filc_ptr_ptr(from_fiber_context_ptr);
    filc_fiber_context* to_fiber_context =
        (filc_fiber_context*)filc_ptr_ptr(to_fiber_context_ptr);

    /* In glibc, swapcontext with from==to is almost a no-op, except stuff happens with the signal
       mask.

       This behavior is not guaranteed by POSIX.

       I think it's safest to just reject programs that do this, even though it would not be that
       hard to support it. */
    FILC_CHECK(
        from_fiber_context != to_fiber_context,
        NULL,
        "cannot call swapcontext with from == to (from/to fiber context = %s).",
        filc_ptr_to_new_string(from_fiber_context_ptr));
    
    if (from_fiber_context < to_fiber_context) {
        pas_lock_lock(&from_fiber_context->lock);
        pas_lock_lock(&to_fiber_context->lock);
    } else {
        pas_lock_lock(&to_fiber_context->lock);
        pas_lock_lock(&from_fiber_context->lock);
    }

    check_target_context(my_thread, to_fiber_context);
    
    FILC_CHECK(
        from_fiber_context->state == filc_fiber_context_running ||
        from_fiber_context->state == filc_fiber_context_uninitialized ||
        from_fiber_context->state == filc_fiber_context_after_getcontext,
        NULL,
        "cannot call swapcontext to switch from a context unless it's running or makecontext hasn't "
        "been called yet "
        "(from fiber context ptr = %s, state = %s).",
        filc_ptr_to_new_string(from_fiber_context_ptr),
        filc_fiber_context_state_get_string(from_fiber_context->state));
    if (from_fiber_context->state == filc_fiber_context_running) {
        check_context_ownership(my_thread, from_fiber_context);
        FILC_CHECK(
            my_thread->carrier->current_fiber_context == from_fiber_context,
            NULL,
            "cannot call swapcontext to switch from a running context unless it's the context that "
            "this thread is running "
            "(from fiber context ptr = %s, current fiber context = %s).",
            filc_ptr_to_new_string(from_fiber_context_ptr),
            filc_object_to_new_string(
                filc_object_for_special_payload(my_thread->carrier->current_fiber_context)));
        PAS_ASSERT(my_thread->stack_limit == from_fiber_context->stack_limit.stack_limit);
        PAS_ASSERT(my_thread->stack_top == from_fiber_context->stack_limit.stack_top);
    } else {
        PAS_ASSERT(from_fiber_context->state == filc_fiber_context_uninitialized ||
                   from_fiber_context->state == filc_fiber_context_after_getcontext);
        take_context_ownership(my_thread, from_fiber_context);
        filc_fiber_context* stack_owner = my_thread->carrier->current_fiber_context;
        if (stack_owner && (stack_owner->stack_owner || stack_owner->stack)) {
            /* You either have a stack or a stack owner!

               You'll have a stack if the current context was initialized using makecontext.

               You'll have a stack_owner if the current context was initialized using this code
               path. */
            PAS_ASSERT(!!stack_owner->stack_owner != !!stack_owner->stack);
            if (stack_owner->stack_owner) {
                stack_owner = stack_owner->stack_owner;
                PAS_ASSERT(!stack_owner->stack_owner);
                PAS_ASSERT(stack_owner->stack);
            }
            PAS_ASSERT(!stack_owner->stack_owner);
            PAS_ASSERT(stack_owner->stack);
            stack_owner->stack_ref_count++;
            filc_store_barrier(my_thread, filc_object_for_special_payload(stack_owner));
            from_fiber_context->stack_owner = stack_owner;
        }
        from_fiber_context->stack_limit.stack_limit = my_thread->stack_limit;
        from_fiber_context->stack_limit.stack_top = my_thread->stack_top;
        filc_store_barrier(my_thread, filc_object_for_special_payload(from_fiber_context));
        my_thread->carrier->current_fiber_context = from_fiber_context;
    }

    if (filc_current_marking_state && !from_fiber_context->is_grey) {
        filc_raw_ptr_array_add(&my_thread->carrier->grey_fibers, from_fiber_context);
        from_fiber_context->is_grey = true;
    }
    from_fiber_context->state = filc_fiber_context_runnable;
    if (!filc_fiber_context_is_on_fiber_stack(from_fiber_context)) {
        PAS_ASSERT(!my_thread->is_fiber_exec);
        PAS_ASSERT(!my_thread->native_stack_fiber_context);
        my_thread->native_stack_fiber_context = from_fiber_context;
    }

    from_fiber_context->top_frame = my_thread->top_frame;
    my_thread->top_frame = NULL;
    from_fiber_context->top_native_frame = my_thread->top_native_frame;
    my_thread->top_native_frame = NULL;
    filc_raw_ptr_array_destruct(&from_fiber_context->allocation_roots);
    from_fiber_context->allocation_roots = my_thread->allocation_roots;
    filc_raw_ptr_array_construct(&my_thread->allocation_roots);
    from_fiber_context->special_signal_deferral_depth = my_thread->special_signal_deferral_depth;
    my_thread->special_signal_deferral_depth = 0;

    PAS_ASSERT(my_thread->carrier->current_fiber_context == from_fiber_context);
    my_thread->carrier->switching_to_fiber_context = to_fiber_context;
    fiber_context_receive_sigset_from_user(to_fiber_context);
    prepare_stack_limit_for_switch(my_thread, to_fiber_context);
    PAS_ASSERT(!swapcontext(&from_fiber_context->context, &to_fiber_context->context));

    filc_thread* hopefully_my_thread = finish_switch_to_fiber_context();

    PAS_ASSERT(hopefully_my_thread == my_thread);
    PAS_ASSERT(my_thread->carrier->current_fiber_context == from_fiber_context);
    PAS_ASSERT(from_fiber_context->state == filc_fiber_context_running);
}

/* If a thread exits while it is running a fiber, then the context that is suspended on the thread's own
   stack can never be resumed, but the user can still hold on to it. Its frames are about to go away
   together with the stack, so make sure that the GC does not look for them. */
static void retire_native_stack_fiber_context(filc_thread* thread)
{
    filc_fiber_context* fiber_context = thread->native_stack_fiber_context;
    if (!fiber_context)
        return;

    pas_lock_lock(&fiber_context->lock);
    PAS_ASSERT(fiber_context->state == filc_fiber_context_runnable);
    PAS_ASSERT(!filc_fiber_context_is_on_fiber_stack(fiber_context));
    fiber_context->top_frame = NULL;
    destruct_native_frames(fiber_context);
    filc_raw_ptr_array_destruct(&fiber_context->allocation_roots);
    filc_raw_ptr_array_construct(&fiber_context->allocation_roots);
    /* This is what setcontext does to the context that it leaves behind. */
    fiber_context->state = filc_fiber_context_running;
    pas_lock_unlock(&fiber_context->lock);

    thread->native_stack_fiber_context = NULL;
}

/* Fibers outlive the threads that suspend them, so the GC has to learn about the fibers that this
   thread has suspended during marking. */
static void drain_grey_fibers(filc_thread* my_thread)
{
    size_t index;
    for (index = my_thread->grey_fibers.size; index--;) {
        filc_fiber_context* fiber_context = (filc_fiber_context*)my_thread->grey_fibers.array[index];
        pas_lock_lock(&fiber_context->lock);
        if (fiber_context->is_grey) {
            if (filc_current_marking_state) {
                filc_fiber_context_mark_saved_state_holding_lock(
                    fiber_context, FUGC_MARKER, &my_thread->mark_stack);
            } else
                fiber_context->is_grey = false;
        }
        pas_lock_unlock(&fiber_context->lock);
    }
    filc_raw_ptr_array_reset(&my_thread->grey_fibers);
}
#else /* FILC_HAS_FIBER_CONTEXT -> so !FILC_HAS_FIBER_CONTEXT */
filc_ptr filc_native_zfiber_context_new(filc_thread* my_thread)
{
    PAS_UNUSED_PARAM(my_thread);
    filc_internal_panic(NULL, "zfiber_context_new not supported.");
}

void filc_native_zfiber_context_bind_sigset(filc_thread* my_thread, filc_ptr fiber_context_ptr,
                                            filc_ptr sigset_ptr)
{
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(fiber_context_ptr);
    PAS_UNUSED_PARAM(sigset_ptr);
    filc_internal_panic(NULL, "zfiber_context_bind_sigset not supported.");
}

void filc_native_zfiber_context_getcontext(filc_thread* my_thread, filc_ptr fiber_context_ptr)
{
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(fiber_context_ptr);
    filc_internal_panic(NULL, "zfiber_context_getcontext not supported.");
}

void filc_native_zfiber_context_setcontext(filc_thread* my_thread, filc_ptr fiber_context_ptr)
{
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(fiber_context_ptr);
    filc_internal_panic(NULL, "zfiber_context_setcontext not supported.");
}

void filc_native_zfiber_context_makecontext(filc_thread* my_thread, filc_ptr fiber_context_ptr,
                                            size_t stack_size, filc_ptr closure_ptr)
{
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(fiber_context_ptr);
    PAS_UNUSED_PARAM(stack_size);
    PAS_UNUSED_PARAM(closure_ptr);
    filc_internal_panic(NULL, "zfiber_context_makecontext not supported.");
}

void filc_native_zfiber_context_swapcontext(filc_thread* my_thread, filc_ptr from_fiber_context_ptr,
                                            filc_ptr to_fiber_context_ptr)
{
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(from_fiber_context_ptr);
    PAS_UNUSED_PARAM(to_fiber_context_ptr);
    filc_internal_panic(NULL, "zfiber_context_swapcontext not supported.");
}
#endif /* FILC_HAS_FIBER_CONTEXT -> so end of !FILC_HAS_FIBER_CONTEXT */

filc_ptr filc_native_zclosure_new(filc_thread* my_thread, filc_ptr function_ptr, filc_ptr data_ptr)
{
    filc_check_function_call(function_ptr);
    filc_function* old_function = (filc_function*)filc_ptr_ptr(function_ptr);
    filc_object* new_object = (filc_object*)filc_thread_allocate(
        my_thread, sizeof(filc_object) + sizeof(filc_closure)).begin;
    new_object->upper = filc_object_lower_not_null(new_object);
    new_object->aux = filc_aux_create(
        filc_object_flags_create(0, FILC_SPECIAL_TYPE_FUNCTION, 0),
        filc_object_lower_not_null(new_object));
    filc_closure* new_function = (filc_closure*)
        filc_object_special_payload_with_manual_tracking(new_object);
    new_function->base = *old_function;
    filc_flight_ptr_store(my_thread, &new_function->data_ptr, data_ptr);
    return filc_ptr_create_with_object_and_ptr_and_manual_tracking(new_object, new_function);
}

filc_ptr filc_native_zclosure_get_data(filc_thread* my_thread, filc_ptr function_ptr)
{
    PAS_UNUSED_PARAM(my_thread);
    filc_check_function_call(function_ptr);
    check_closure(filc_ptr_object(function_ptr), NULL);
    filc_closure* function = (filc_closure*)
        filc_object_special_payload_with_manual_tracking(filc_ptr_object(function_ptr));
    return filc_flight_ptr_load_with_manual_tracking(&function->data_ptr);
}

void filc_native_zclosure_set_data(filc_thread* my_thread, filc_ptr function_ptr, filc_ptr data_ptr)
{
    filc_check_function_call(function_ptr);
    check_closure(filc_ptr_object(function_ptr), NULL);
    filc_closure* function = (filc_closure*)
        filc_object_special_payload_with_manual_tracking(filc_ptr_object(function_ptr));
    filc_flight_ptr_store(my_thread, &function->data_ptr, data_ptr);
}

#ifdef __x86_64__

static void cpuid_impl(unsigned leaf, unsigned count, filc_ptr eax_ptr, filc_ptr ebx_ptr,
                       filc_ptr ecx_ptr, filc_ptr edx_ptr)
{
    unsigned eax = leaf;
    unsigned ebx = 0;
    unsigned ecx = count;
    unsigned edx = 0;
    asm volatile("cpuid"
                 : "+a"(eax), "+b"(ebx), "+c"(ecx), "+d"(edx));
    filc_check_write(eax_ptr, sizeof(int32_t));
    filc_check_write(ebx_ptr, sizeof(int32_t));
    filc_check_write(ecx_ptr, sizeof(int32_t));
    filc_check_write(edx_ptr, sizeof(int32_t));
    *(unsigned*)filc_ptr_ptr(eax_ptr) = eax;
    *(unsigned*)filc_ptr_ptr(ebx_ptr) = ebx;
    *(unsigned*)filc_ptr_ptr(ecx_ptr) = ecx;
    *(unsigned*)filc_ptr_ptr(edx_ptr) = edx;
}

void filc_native_zcpuid(filc_thread* my_thread, unsigned leaf, filc_ptr eax_ptr, filc_ptr ebx_ptr,
                        filc_ptr ecx_ptr, filc_ptr edx_ptr)
{
    PAS_UNUSED_PARAM(my_thread);
    cpuid_impl(leaf, 0, eax_ptr, ebx_ptr, ecx_ptr, edx_ptr);
}

void filc_native_zcpuid_count(filc_thread* my_thread, unsigned leaf, unsigned count, filc_ptr eax_ptr,
                              filc_ptr ebx_ptr, filc_ptr ecx_ptr, filc_ptr edx_ptr)
{
    PAS_UNUSED_PARAM(my_thread);
    cpuid_impl(leaf, count, eax_ptr, ebx_ptr, ecx_ptr, edx_ptr);
}

unsigned long filc_native_zxgetbv(filc_thread* my_thread)
{
    PAS_UNUSED_PARAM(my_thread);
    unsigned low;
    unsigned high;
    asm volatile("xgetbv"
                 : "=a"(low), "=d"(high)
                 : "c"(0));
    return (unsigned long)low | ((unsigned long)high << (unsigned long)32);
}

#endif /* __x86_64__ */

/* The zegarmistrz host calls (is_in_zegarmistrz, zegarmistrz_poison_range,
   zegarmistrz_unpoison_range, zegarmistrz_unpoison_int64) no longer have
   runtime natives: guest code, pizlonated or not, reaches the emulator
   through the labeled-snippet inline assembly emitted by
   projects/zegarmistrz/include/zegarmistrz.h, which FilPizlonator's
   inline-assembly checker allowlists for pizlonated code (see the
   matchZegarmistrzSnippet path in validateSafeInlineAsm). */

filc_ptr filc_pizlonated_errno_handler;

void filc_native_zregister_sys_errno_handler(filc_thread* my_thread, filc_ptr errno_handler)
{
    PAS_UNUSED_PARAM(my_thread);
    FILC_CHECK(
        filc_ptr_is_totally_null(filc_pizlonated_errno_handler),
        NULL,
        "errno handler already registered.");
    filc_flight_ptr_store(my_thread, &filc_pizlonated_errno_handler, errno_handler);
}

filc_ptr filc_pizlonated_dlerror_handler;

void filc_native_zregister_sys_dlerror_handler(filc_thread* my_thread, filc_ptr dlerror_handler)
{
    PAS_UNUSED_PARAM(my_thread);
    FILC_CHECK(
        filc_ptr_is_totally_null(filc_pizlonated_dlerror_handler),
        NULL,
        "dlerror handler already registered.");
    filc_flight_ptr_store(my_thread, &filc_pizlonated_dlerror_handler, dlerror_handler);
}

void filc_set_errno(int errno_value)
{
    filc_thread* my_thread = filc_get_my_thread();
    if (filc_dump_errnos) {
        pas_log("[%d] Setting errno! System errno = %d, system error = %s\n",
                getpid(), errno_value, strerror(errno_value));
        filc_thread_dump_stack(my_thread, pas_log_stream);
    }
    FILC_CHECK(
        !filc_ptr_is_totally_null(filc_pizlonated_errno_handler),
        NULL,
        "errno handler not registered when trying to set errno = %d.", errno_value);
    filc_call_user_void_int(
        my_thread, filc_flight_ptr_load(my_thread, &filc_pizlonated_errno_handler), errno_value);
}

void filc_native_zset_errno(filc_thread* my_thread, int errno_value)
{
    PAS_UNUSED_PARAM(my_thread);
    filc_set_errno(errno_value);
}

void filc_set_dlerror(const char* error, const char* context)
{
    filc_thread* my_thread = filc_get_my_thread();
    if (filc_dump_errnos) {
        pas_log("[%d] Setting dlerror! message = %s, context = %s\n",
                getpid(), error, context);
        filc_thread_dump_stack(my_thread, pas_log_stream);
    }
    FILC_CHECK(
        !filc_ptr_is_totally_null(filc_pizlonated_dlerror_handler),
        NULL,
        "dlerror handler not registered when trying to set dlerror = %s.", error);
    filc_call_user_void_ptr(
        my_thread, filc_flight_ptr_load(my_thread, &filc_pizlonated_dlerror_handler),
        filc_strdup(my_thread, error));
}

void filc_extract_user_iovec_entry(filc_thread* my_thread, filc_ptr user_iov_entry_ptr,
                                   filc_ptr* user_iov_base, size_t* iov_len)
{
    filc_check_read(user_iov_entry_ptr, sizeof(struct iovec));
    struct iovec* user_iov_entry = (struct iovec*)filc_ptr_ptr(user_iov_entry_ptr);
    *user_iov_base = filc_load_ptr_at(my_thread, user_iov_entry_ptr, &user_iov_entry->iov_base);
    *iov_len = user_iov_entry->iov_len;
}

void filc_prepare_iovec_entry(filc_thread* my_thread, filc_ptr user_iov_entry_ptr,
                              struct iovec* iov_entry, filc_extended_access_kind access_kind)
{
    filc_ptr user_iov_base;
    size_t iov_len;
    filc_extract_user_iovec_entry(my_thread, user_iov_entry_ptr, &user_iov_base, &iov_len);
    filc_check_extended_access(user_iov_base, iov_len, access_kind);
    iov_entry->iov_base = filc_ptr_ptr(user_iov_base);
    iov_entry->iov_len = iov_len;
}

struct iovec* filc_prepare_iovec(filc_thread* my_thread, filc_ptr user_iov, size_t iovcnt,
                                 filc_extended_access_kind access_kind)
{
    struct iovec* iov;
    size_t index;
    iov = (struct iovec*)filc_bmalloc_allocate_tmp(
        my_thread, filc_mul_size(sizeof(struct iovec), iovcnt));
    for (index = 0; index < (size_t)iovcnt; ++index) {
        filc_prepare_iovec_entry(
            my_thread, filc_ptr_with_offset(user_iov, filc_mul_size(sizeof(struct iovec), index)),
            iov + index, access_kind);
    }
    return iov;
}

static bool is_reserved_fd(int fd)
{
    if (file_log_fd < 0)
        return false;
    return fd == file_log_fd;
}

static void check_fd(int fd)
{
    FILC_ASSERT(!is_reserved_fd(fd), NULL);
}

ssize_t filc_native_zsys_writev(filc_thread* my_thread, int fd, filc_ptr user_iov, int iovcnt)
{
    check_fd(fd);
    ssize_t result;
    struct iovec* iov = filc_prepare_iovec(my_thread, user_iov, iovcnt, filc_extended_read_access);
    filc_exit(my_thread);
    result = writev(fd, iov, iovcnt);
    int my_errno = errno;
    filc_enter(my_thread);
    if (result < 0)
        filc_set_errno(my_errno);
    return result;
}

ssize_t filc_native_zsys_read(filc_thread* my_thread, int fd, filc_ptr buf, size_t size)
{
    check_fd(fd);
    filc_check_write(buf, size);
    return FILC_SYSCALL(my_thread, read(fd, filc_ptr_ptr(buf), size));
}

ssize_t filc_native_zsys_readv(filc_thread* my_thread, int fd, filc_ptr user_iov, int iovcnt)
{
    check_fd(fd);
    ssize_t result;
    struct iovec* iov = filc_prepare_iovec(my_thread, user_iov, iovcnt, filc_extended_write_access);
    filc_exit(my_thread);
    result = readv(fd, iov, iovcnt);
    int my_errno = errno;
    filc_enter(my_thread);
    if (result < 0)
        filc_set_errno(my_errno);
    return result;
}

ssize_t filc_native_zsys_write(filc_thread* my_thread, int fd, filc_ptr buf, size_t size)
{
    check_fd(fd);
    filc_check_read(buf, size);
    return FILC_SYSCALL(my_thread, write(fd, filc_ptr_ptr(buf), size));
}

int filc_native_zsys_close_impl(filc_thread* my_thread, int fd)
{
    if (is_reserved_fd(fd))
        return 0;
    filc_exit(my_thread);
    int result = close(fd);
    int my_errno = errno;
    filc_enter(my_thread);
    if (result < 0)
        filc_set_errno(my_errno);
    return result;
}

long filc_native_zsys_lseek(filc_thread* my_thread, int fd, long offset, int whence)
{
    check_fd(fd);
    filc_exit(my_thread);
    long result = lseek(fd, offset, whence);
    int my_errno = errno;
    filc_enter(my_thread);
    if (result < 0)
        filc_set_errno(my_errno);
    return result;
}

void filc_native_zsys_exit_soft(filc_thread* my_thread, int return_code)
{
    static const bool verbose = false;
    if (verbose) {
        pas_log("%d: Soft exiting!\n", getpid());
        filc_thread_dump_stack(my_thread, pas_log_stream);
    }
    at_exit_hook();
    filc_exit(my_thread);
    exit(return_code);
    PAS_ASSERT(!"Should not be reached");
}

void filc_native_zsys_exit_hard(filc_thread* my_thread, int return_code)
{
    static const bool verbose = false;
    if (verbose) {
        pas_log("%d: Hard exiting!\n", getpid());
        filc_thread_dump_stack(my_thread, pas_log_stream);
    }
    at_exit_hook();
    filc_exit(my_thread);
    _Exit(return_code);
    PAS_ASSERT(!"Should not be reached");
}

unsigned filc_native_zsys_getuid(filc_thread* my_thread)
{
    filc_exit(my_thread);
    unsigned result = getuid();
    filc_enter(my_thread);
    return result;
}

unsigned filc_native_zsys_geteuid(filc_thread* my_thread)
{
    filc_exit(my_thread);
    unsigned result = geteuid();
    filc_enter(my_thread);
    return result;
}

unsigned filc_native_zsys_getgid(filc_thread* my_thread)
{
    filc_exit(my_thread);
    unsigned result = getgid();
    filc_enter(my_thread);
    return result;
}

unsigned filc_native_zsys_getegid(filc_thread* my_thread)
{
    filc_exit(my_thread);
    unsigned result = getegid();
    filc_enter(my_thread);
    return result;
}

int filc_native_zsys_open(filc_thread* my_thread, filc_ptr path_ptr, int flags,
                          filc_cc_cursor* args)
{
    static const bool verbose = false;
    unsigned mode = 0;
    if (verbose)
        pas_log("args = %s\n", filc_cc_cursor_to_new_string(*args));
    if (filc_cc_cursor_has_next(args, FILC_WORD_SIZE)) {
        mode = filc_cc_cursor_get_next_unsigned(my_thread, args);
        if (verbose)
            pas_log("got mode = %u\n", mode);
    }
    char* path = filc_check_and_get_tmp_str(my_thread, path_ptr);
    if (verbose)
        pas_log("doing an open with path = %s, flags = %d, mode = %u.\n", path, flags, mode);
    int result = FILC_SYSCALL(my_thread, open(path, flags, (mode_t)mode));
    if (result < 0 && filc_dump_errnos)
        pas_log("[%d] open(2) failed for path = %s\n", pas_getpid(), path);
    return result;
}

int filc_native_zsys_getpid(filc_thread* my_thread)
{
    filc_exit(my_thread);
    int result = getpid();
    filc_enter(my_thread);
    return result;
}

int filc_native_zsys_clock_gettime(filc_thread* my_thread, int clock_id, filc_ptr timespec_ptr)
{
    /* Fun fact: this syscall is often extremely cheap, like it's a vdso thing.
       
       Maybe that means we don't have to filc_exit?
    
       There are lots of other syscalls like that (mostly to do with time). */
    filc_check_write(timespec_ptr, sizeof(struct timespec));
    return FILC_SYSCALL(
        my_thread, clock_gettime(clock_id, (struct timespec*)filc_ptr_ptr(timespec_ptr)));
}

int filc_native_zsys_fstatat(
    filc_thread* my_thread, int fd, filc_ptr path_ptr, filc_ptr stat_ptr, int flag)
{
    check_fd(fd);
    char* path = filc_check_and_get_tmp_str(my_thread, path_ptr);
    filc_check_write(stat_ptr, sizeof(struct stat));
    return FILC_SYSCALL(my_thread, fstatat(fd, path, (struct stat*)filc_ptr_ptr(stat_ptr), flag));
}

int filc_native_zsys_fstat(filc_thread* my_thread, int fd, filc_ptr stat_ptr)
{
    check_fd(fd);
    filc_check_write(stat_ptr, sizeof(struct stat));
    return FILC_SYSCALL(my_thread, fstat(fd, (struct stat*)filc_ptr_ptr(stat_ptr)));
}

#if PAS_COSMO
/* Cosmo's struct sigaction has `uint32_t sa_flags` instead of musl's
   `int sa_flags`. */
static bool from_user_sa_flags(uint32_t user_flags, uint32_t* flags)
#else /* PAS_COSMO -> so !PAS_COSMO */
static bool from_user_sa_flags(int user_flags, int* flags)
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
{
    *flags = user_flags;
    return true;
}

#if PAS_COSMO
static uint32_t to_user_sa_flags(uint32_t sa_flags)
#else /* PAS_COSMO -> so !PAS_COSMO */
static int to_user_sa_flags(int sa_flags)
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
{
    return sa_flags;
}

bool filc_native_zis_unsafe_signal_for_kill(filc_thread* my_thread, int signo)
{
    PAS_UNUSED_PARAM(my_thread);
    return is_unsafe_signal_for_kill(signo);
}

bool filc_native_zis_unsafe_signal_for_handlers(filc_thread* my_thread, int signo)
{
    PAS_UNUSED_PARAM(my_thread);
    return is_unsafe_signal_for_handlers(signo);
}

static bool is_special_signal_handler(void* handler)
{
    return handler == SIG_DFL || handler == SIG_IGN;
}

static filc_ptr to_user_special_signal_handler(void* handler)
{
    PAS_ASSERT(is_special_signal_handler(handler));
    return filc_ptr_forge_invalid(handler);
}

int filc_native_zsys_sigaction(
    filc_thread* my_thread, int signum, filc_ptr act_ptr, filc_ptr oact_ptr)
{
    static const bool verbose = false;

    if (verbose)
        pas_log("[%d] sigaction on signum = %d\n", getpid(), signum);
    
    if (signum < 0 || signum > FILC_MAX_USER_SIGNUM) {
        if (verbose)
            pas_log("bogus signum.\n");
        filc_set_errno(EINVAL);
        return -1;
    }
    if (filc_ptr_ptr(act_ptr))
        check_user_sigaction(act_ptr, filc_read_access);
    struct sigaction* user_act = (struct sigaction*)filc_ptr_ptr(act_ptr);
    struct sigaction* user_oact = (struct sigaction*)filc_ptr_ptr(oact_ptr);
    struct sigaction act;
    struct sigaction oact;
    filc_signal_handler* new_handler = NULL;
    if (user_act) {
        filc_from_user_sigset(&user_act->sa_mask, &act.sa_mask);
        if (!from_user_sa_flags(user_act->sa_flags, &act.sa_flags)) {
            if (verbose)
                pas_log("Bad sa_flags\n");
            filc_set_errno(EINVAL);
            return -1;
        }
        if (verbose)
            pas_log("restart = %s\n", (act.sa_flags & SA_RESTART) ? "yes" : "no");
        filc_ptr user_handler = filc_load_ptr_at(my_thread, act_ptr, &user_act->sa_handler);
        if (is_unsafe_signal_for_handlers(signum) && filc_ptr_ptr(act_ptr) != SIG_DFL) {
            if (verbose)
                pas_log("invalid signum and act's handler is not SIG_DFL.\n");
            filc_set_errno(ENOSYS);
            return -1;
        }
        if (is_special_signal_handler(filc_ptr_ptr(user_handler))) {
            if (verbose)
                pas_log("setting special handler %p\n", filc_ptr_ptr(user_handler));
            act.sa_handler = (void(*)(int))filc_ptr_ptr(user_handler);
        } else {
            PAS_ASSERT(!is_unsafe_signal_for_handlers(signum));
            if (verbose)
                pas_log("setting user handler %p\n", filc_ptr_ptr(user_handler));
            filc_check_function_call(user_handler);
            new_handler = (filc_signal_handler*)filc_object_special_payload(
                my_thread, filc_allocate_special(
                    my_thread, sizeof(filc_signal_handler), 1, FILC_SPECIAL_TYPE_SIGNAL_HANDLER));
            filc_flight_ptr_store(my_thread, &new_handler->function_ptr, user_handler);
            new_handler->mask = act.sa_mask;
            new_handler->user_signum = signum;
            new_handler->flags = act.sa_flags;
            new_handler->dump_heap =
                filc_dump_heap_on_signal && filc_dump_heap_on_signal == (unsigned)signum;
            new_handler->dump_stacks =
                filc_dump_stacks_on_signal && filc_dump_stacks_on_signal == (unsigned)signum;
            pas_store_store_fence();
            PAS_ASSERT((unsigned)signum <= FILC_MAX_USER_SIGNUM);
            act.sa_sigaction = signal_pizlonator;
            act.sa_flags |= SA_SIGINFO; /* the signal_pizlonator always wants siginfo. FIXME: we could
                                           optimize this so that we use siginfo-less handler for those
                                           cases where the user didn't want siginfo, and that would
                                           make stuff faster and use less memory. */
        }
    }
    if (user_oact)
        pas_zero_memory(&oact, sizeof(struct sigaction));
    filc_increase_special_signal_deferral_depth(my_thread);
    filc_exit(my_thread);
    int result = sigaction(signum, user_act ? &act : NULL, user_oact ? &oact : NULL);
    int my_errno = errno;
    filc_enter(my_thread);
    if (result < 0) {
        filc_decrease_special_signal_deferral_depth(my_thread);
        if (verbose)
            pas_log("Got an actual errno from sigaction.\n");
        filc_set_errno(my_errno);
        return -1;
    }
    if (user_oact) {
        check_user_sigaction(oact_ptr, filc_write_access);
        if (is_unsafe_signal_for_handlers(signum)) {
            if (oact.sa_handler != SIG_DFL &&
                oact.sa_handler != SIG_IGN) {
                pas_log("Unexpected value of oact.sa_handler for signal %d: %p\n",
                        signum, oact.sa_handler);
            }
            PAS_ASSERT(oact.sa_handler == SIG_DFL ||
                       oact.sa_handler == SIG_IGN);
        }
        filc_signal_handler* old_handler = filc_signal_table[signum];
        if (is_special_signal_handler((void*)oact.sa_handler)) {
            filc_store_ptr_at(my_thread, oact_ptr, &user_oact->sa_handler,
                              to_user_special_signal_handler((void*)oact.sa_handler));
        } else {
            PAS_ASSERT(old_handler);
            PAS_ASSERT(oact.sa_sigaction == signal_pizlonator);
            PAS_ASSERT((unsigned)signum <= FILC_MAX_USER_SIGNUM);
            filc_store_ptr_at(my_thread, oact_ptr, &user_oact->sa_handler,
                              filc_flight_ptr_load(my_thread, &old_handler->function_ptr));
        }
        user_oact->sa_flags = to_user_sa_flags(oact.sa_flags);
        if (verbose)
            pas_log("old flags = %u\n", user_oact->sa_flags);
        if (old_handler) {
            if ((old_handler->flags & SA_SIGINFO))
                user_oact->sa_flags |= SA_SIGINFO;
            else
                user_oact->sa_flags &= ~SA_SIGINFO;
            if (verbose)
                pas_log("old flags after fixing  = %u\n", user_oact->sa_flags);
        }
        filc_to_user_sigset(&oact.sa_mask, &user_oact->sa_mask);
    }
    if (user_act) {
        filc_store_barrier(my_thread, filc_object_for_special_payload(new_handler));
        filc_signal_table[signum] = new_handler;
    }
    filc_decrease_special_signal_deferral_depth(my_thread);
    return 0;
}

int filc_native_zsys_pipe(filc_thread* my_thread, filc_ptr fds_ptr)
{
    filc_check_write(fds_ptr, sizeof(int) * 2);
    return FILC_SYSCALL(my_thread, pipe((int*)filc_ptr_ptr(fds_ptr)));
}

static size_t fd_set_size_in_bytes(size_t nfds)
{
    return (nfds + 7) / 8;
}

int filc_native_zsys_select(filc_thread* my_thread, int nfds,
                            filc_ptr readfds_ptr, filc_ptr writefds_ptr, filc_ptr exceptfds_ptr,
                            filc_ptr timeout_ptr)
{
    if (nfds < 0) {
        filc_set_errno(EINVAL);
        return -1;
    }
    if (filc_ptr_ptr(readfds_ptr))
        filc_check_write(readfds_ptr, fd_set_size_in_bytes(nfds));
    if (filc_ptr_ptr(writefds_ptr))
        filc_check_write(writefds_ptr, fd_set_size_in_bytes(nfds));
    if (filc_ptr_ptr(exceptfds_ptr))
        filc_check_write(exceptfds_ptr, fd_set_size_in_bytes(nfds));
    if (filc_ptr_ptr(timeout_ptr))
        filc_check_write(timeout_ptr, sizeof(struct timeval));
    fd_set* readfds = (fd_set*)filc_ptr_ptr(readfds_ptr);
    fd_set* writefds = (fd_set*)filc_ptr_ptr(writefds_ptr);
    fd_set* exceptfds = (fd_set*)filc_ptr_ptr(exceptfds_ptr);
    struct timeval* timeout = (struct timeval*)filc_ptr_ptr(timeout_ptr);
    return FILC_SYSCALL(my_thread, select(nfds, readfds, writefds, exceptfds, timeout));
}

void filc_native_zsys_sched_yield(filc_thread* my_thread)
{
    filc_exit(my_thread);
    sched_yield();
    filc_enter(my_thread);
}

int filc_native_zsys_getrlimit(filc_thread* my_thread, int resource, filc_ptr rlim_ptr)
{
#if PAS_GLIBC
    PAS_ASSERT(sizeof(rlim_t) == sizeof(rlim64_t));
#endif
    filc_check_write(rlim_ptr, sizeof(struct rlimit));
    return FILC_SYSCALL(my_thread, getrlimit(resource, (struct rlimit*)filc_ptr_ptr(rlim_ptr)));
}

unsigned filc_native_zsys_umask(filc_thread* my_thread, unsigned mask)
{
    filc_exit(my_thread);
    unsigned result = umask(mask);
    filc_enter(my_thread);
    return result;
}

int filc_native_zsys_getitimer(filc_thread* my_thread, int which, filc_ptr value_ptr)
{
    filc_check_write(value_ptr, sizeof(struct itimerval));
    return FILC_SYSCALL(my_thread, getitimer(which, (struct itimerval*)filc_ptr_ptr(value_ptr)));
}

int filc_native_zsys_setitimer(filc_thread* my_thread, int which, filc_ptr new_value_ptr,
                               filc_ptr old_value_ptr)
{
    if (filc_ptr_ptr(new_value_ptr))
        filc_check_read(new_value_ptr, sizeof(struct itimerval));
    if (filc_ptr_ptr(old_value_ptr))
        filc_check_write(old_value_ptr, sizeof(struct itimerval));
    return FILC_SYSCALL(my_thread, setitimer(which,
                                             (const struct itimerval*)filc_ptr_ptr(new_value_ptr),
                                             (struct itimerval*)filc_ptr_ptr(old_value_ptr)));
}

int filc_native_zsys_pause(filc_thread* my_thread)
{
    static const bool verbose = false;
    if (verbose) {
        pas_log("[%d] pausing!\n", getpid());
        dump_signals_mask();
        filc_thread_dump_stack(my_thread, pas_log_stream);

        struct sigaction sa;
        PAS_ASSERT(!sigaction(SIGCHLD, NULL, &sa));
        pas_log("SIGCHLD restart = %s\n", (sa.sa_flags & SA_RESTART) ? "yes" : "no");
        pas_log("SIGCHLD flags = 0x%x\n", sa.sa_flags);
    }
    filc_exit(my_thread);
    int result = pause();
    int my_errno = errno;
    filc_enter(my_thread);
    if (verbose)
        pas_log("[%d] pause returned.\n", getpid());
    PAS_ASSERT(result == -1);
    filc_set_errno(my_errno);
    return -1;
}

int filc_native_zsys_pselect(filc_thread* my_thread, int nfds,
                             filc_ptr readfds_ptr, filc_ptr writefds_ptr, filc_ptr exceptfds_ptr,
                             filc_ptr timeout_ptr, filc_ptr sigmask_ptr)
{
    if (nfds < 0) {
        filc_set_errno(EINVAL);
        return -1;
    }
    if (filc_ptr_ptr(readfds_ptr))
        filc_check_write(readfds_ptr, fd_set_size_in_bytes(nfds));
    if (filc_ptr_ptr(writefds_ptr))
        filc_check_write(writefds_ptr, fd_set_size_in_bytes(nfds));
    if (filc_ptr_ptr(exceptfds_ptr))
        filc_check_write(exceptfds_ptr, fd_set_size_in_bytes(nfds));
    if (filc_ptr_ptr(timeout_ptr))
        filc_check_read(timeout_ptr, sizeof(struct timespec));
    if (filc_ptr_ptr(sigmask_ptr))
        filc_check_user_sigset(sigmask_ptr, filc_read_access);
    fd_set* readfds = (fd_set*)filc_ptr_ptr(readfds_ptr);
    fd_set* writefds = (fd_set*)filc_ptr_ptr(writefds_ptr);
    fd_set* exceptfds = (fd_set*)filc_ptr_ptr(exceptfds_ptr);
    struct timespec* timeout = (struct timespec*)filc_ptr_ptr(timeout_ptr);
    sigset_t* user_sigmask = (sigset_t*)filc_ptr_ptr(sigmask_ptr);
    sigset_t sigmask;
    if (user_sigmask)
        filc_from_user_sigset(user_sigmask, &sigmask);
    return FILC_SYSCALL(my_thread, pselect(nfds, readfds, writefds, exceptfds, timeout,
                                           user_sigmask ? &sigmask : NULL));
}

int filc_native_zsys_kill(filc_thread* my_thread, int pid, int sig)
{
    if (is_unsafe_signal_for_kill(sig)) {
        filc_set_errno(ENOSYS);
        return -1;
    }
    filc_exit(my_thread);
    int result = kill(pid, sig);
    int my_errno = errno;
    filc_enter(my_thread);
    if (result < 0)
        filc_set_errno(my_errno);
    return result;
}

int filc_native_zsys_raise(filc_thread* my_thread, int sig)
{
    if (is_unsafe_signal_for_kill(sig)) {
        filc_set_errno(ENOSYS);
        return -1;
    }
    filc_exit(my_thread);
    int result = raise(sig);
    int my_errno = errno;
    filc_enter(my_thread);
    if (result < 0)
        filc_set_errno(my_errno);
    return result;
}

int filc_native_zsys_raise_without_exit(filc_thread* my_thread, int sig)
{
    PAS_UNUSED_PARAM(my_thread);
    if (is_unsafe_signal_for_kill(sig)) {
        filc_set_errno(ENOSYS);
        return -1;
    }
    int result = raise(sig);
    int my_errno = errno;
    if (result < 0)
        filc_set_errno(my_errno);
    return result;
}

int filc_native_zsys_dup_impl(filc_thread* my_thread, int fd)
{
    check_fd(fd);
    filc_exit(my_thread);
    int result = dup(fd);
    int my_errno = errno;
    filc_enter(my_thread);
    if (result < 0)
        filc_set_errno(my_errno);
    return result;
}

int filc_native_zsys_dup2_impl(filc_thread* my_thread, int oldfd, int newfd)
{
    check_fd(oldfd);
    check_fd(newfd);
    filc_exit(my_thread);
    int result = dup2(oldfd, newfd);
    int my_errno = errno;
    filc_enter(my_thread);
    if (result < 0)
        filc_set_errno(my_errno);
    return result;
}

int filc_native_zsys_sigprocmask(filc_thread* my_thread, int user_how, filc_ptr user_set_ptr,
                                 filc_ptr user_oldset_ptr)
{
    static const bool verbose = false;
    
    int how;
    how = user_how;
    sigset_t* set;
    sigset_t* oldset;
    if (filc_ptr_ptr(user_set_ptr)) {
        filc_check_user_sigset(user_set_ptr, filc_read_access);
        set = (sigset_t*)filc_bmalloc_allocate_tmp(my_thread, sizeof(sigset_t));
        filc_from_user_sigset((sigset_t*)filc_ptr_ptr(user_set_ptr), set);
    } else
        set = NULL;
    if (filc_ptr_ptr(user_oldset_ptr)) {
        oldset = (sigset_t*)filc_bmalloc_allocate_tmp(my_thread, sizeof(sigset_t));
        pas_zero_memory(oldset, sizeof(sigset_t));
    } else
        oldset = NULL;
    filc_exit(my_thread);
    if (verbose)
        pas_log("%s: setting sigmask\n", __PRETTY_FUNCTION__);
    int result = pthread_sigmask(how, set, oldset);
    filc_enter(my_thread);
    if (result) {
        filc_set_errno(result);
        return -1;
    }
    if (filc_ptr_ptr(user_oldset_ptr)) {
        PAS_ASSERT(oldset);
        filc_check_user_sigset(user_oldset_ptr, filc_write_access);
        filc_to_user_sigset(oldset, (sigset_t*)filc_ptr_ptr(user_oldset_ptr));
    }
    return 0;
}

int filc_native_zsys_chdir(filc_thread* my_thread, filc_ptr path_ptr)
{
    char* path = filc_check_and_get_tmp_str(my_thread, path_ptr);
    filc_exit(my_thread);
    int result = chdir(path);
    int my_errno = errno;
    filc_enter(my_thread);
    if (result < 0)
        filc_set_errno(my_errno);
    return result;
}

int filc_native_zsys_fork_impl(filc_thread* my_thread)
{
    static const bool verbose = false;

    /* Need to lock this since fork might happen while another thread is running a global initializer.

       NOTE: global initializers *almost* run user code. The only user code that can run in a global
       init is an ifunc resolver. But the rules for ifunc resolvers are super restrictive already.
       In normal C code, ifunc resolvers are basically not allowed to do any calls into the C library.
       In Fil-C, we allow ifunc resolvers to do *some* amount of calls to the C library, but we don't
       have to guarantee that this will be safe from deadlocks.

       So, we don't have to worry about the lock ordering between the global initialization lock and
       whatever locks are held by pre-fork logic in user libc. We don't need to guarantee that an
       ifunc resolver would be deadlock-free if it called into any libc logic that needed a lock that
       libc would grab pre-fork. */
    lock_global_initialization(my_thread);

    filc_exit(my_thread);
    if (verbose)
        pas_log("blocking signals in fork\n");
    sigset_t fullset;
    sigset_t oldset;
    pas_reasonably_fill_sigset(&fullset);
    PAS_ASSERT(!pthread_sigmask(SIG_BLOCK, &fullset, &oldset));
    if (verbose)
        pas_log("suspending scavenger\n");
    pas_scavenger_suspend();
    if (verbose)
        pas_log("suspending GC\n");
    /* Why can't we stop the world before suspending?
     
       It's tempting. Like it seems that if we could STW before suspending the GC then it removes the
       risk of a confusing panic if someone uses fugc_lock_threads() and fugc_handshake() while
       another thread is forking. That said, those calls shouldn't be used in multithreaded processes
       that fork, since they have to do with installing seccomp filters. The right way to install
       seccomp filters is early during startup before you have any threads.
    
       Here's why that thinking is wrong: if we stop the world, then exited threads keep running. So,
       stopping the world does not ensure that we won't have concurrent calls to things like
       fugc_lock_threads(), fugc_handshake(), filc_soft_handshake(), etc.
    
       The only thing right about this style of thinking is that we don't *yet* have mutator threads
       using soft handshake APIs. */
    fugc_suspend();
    if (verbose)
        pas_log("stopping world\n");
    filc_stop_the_world();
    if (verbose)
        pas_log("telling sampling profiler about fork\n");
    filc_sampling_profiler_before_fork();
    if (verbose)
        pas_log("locking the handshake lock\n");
    /* Eventually, we'll have exited threads using handshake APIs. Even with the world stopped, they
       might go ahead and do that now. Let's make sure they don't. */
    filc_handshake_lock_lock();
    if (verbose)
        pas_log("locking thread list\n");
    filc_thread_list_lock_lock();
    if (verbose)
        pas_log("locking collector thread state\n");
    /* Lock the collector thread state lock, so that no thread can be inside a
       collector_thread_state_lock-protected section of fugc at the instant of the clone.  The GC
       request natives (filc_native_zgc_try_request, filc_native_zgc_request_fresh, and
       filc_native_zgc_wait) run while the thread is exited, so filc_stop_the_world() above does not
       wait for them.  Without this lock, one of those threads could hold
       collector_thread_state_lock at the instant of the clone, in which case the child inherits a
       mutex that is locked by a thread that does not exist in the child.  The child then wedges:
       the collector that fugc_resume() creates needs the lock, and so does any zgc_* call that the
       child makes.  With this lock held, the only possible holder of collector_thread_state_lock at
       the instant of the clone is this thread, which is also the only thread that survives into the
       child; we release the lock below in both the parent and the child.  This is a baseline hold,
       like the global initialization one below, but it's simpler because this lock never interacts
       with the musl fork(2) wrapper's atfork handlers.
       We grab the lock here, and not any earlier, because:
       - It has to be after fugc_suspend() above: fugc_suspend() itself needs
         collector_thread_state_lock to stop the collector and the parallel worker threads, and that
         mutex is not recursive.
       - It has to be after filc_stop_the_world() above.  Entered mutator threads take
         collector_thread_state_lock in the store barrier donation path (barrier_slowest_path_impl
         -> fugc_try_donate, which notifies the collector under the lock whenever it donates into an
         empty global mark stack) and in the live bytes threshold trigger
         (verse_heap_live_bytes_trigger_callback -> fugc's trigger_callback()).  If we held the lock
         while stopping the world, a thread in the middle of one of those notifications could block
         on the lock while still entered, and then filc_stop_the_world() would wait for that thread
         forever.  After filc_stop_the_world() returns, all threads are exited, and filc_enter()
         won't let any thread back in while it has a stop request.
       - It has to be after the handshake lock above, because that's the order that everyone else
         uses.  The threads that hold the handshake lock and then take collector_thread_state_lock
         are threads running soft handshakes (the collector's marking handshakes donate to the
         global mark stack, which notifies the collector under collector_thread_state_lock).  The
         collector is dead after fugc_suspend(); the sampling profiler is kept out of handshakes by
         filc_sampling_profiler_before_fork() above; other soft handshakes only happen in panic dump
         paths, and if one was in flight, then it would have still been holding the handshake lock
         when we tried to take it, so it would have finished before we got the lock.  Nobody holds
         collector_thread_state_lock and then takes the handshake lock, so holding both at once
         cannot deadlock.
       Once we hold this lock, the only threads that can be contending for it are exited threads
       inside zgc_* natives.  Such a thread waits for the lock and takes nothing else while holding
       it, so it needs nothing that we are holding.  In the parent, such a thread gets the lock after
       we release it below.  In the child, such a thread does not exist.  A thread parked in
       fugc_wait() does not block this acquisition, since a condition wait releases the mutex; in
       the parent, the resumed collector wakes that thread once it completes a cycle, like normal,
       and in the child, the parked thread does not exist.
       We don't need the same treatment for global_stack_lock, since none of its takers can be
       holding it at the instant of the clone: the GC threads (the collector and the parallel
       workers) take it, but they are dead because of fugc_suspend() above; mutator threads only
       take it while entered (the barrier donation path asserts that), and there are no entered
       threads after filc_stop_the_world() above.  See the comment on fugc_lock_locks_before_fork()
       in fugc.c for the full enumeration. */
    fugc_lock_locks_before_fork();
    pas_lock_disallowed = true;
    filc_thread* thread;
    for (thread = filc_first_thread; thread; thread = thread->next_thread)
        pas_system_mutex_lock(&thread->lock);
    int result = fork();
    int my_errno = errno;
    pas_lock_disallowed = false;
    /* Release the collector thread state lock baseline hold, in both the parent and the child.  We
       do this here, rather than down where we unlock the handshake and thread list locks, because
       the child's dead thread fixups below call fugc_donate(), and donate_impl() takes
       collector_thread_state_lock to notify the collector whenever it donates into an empty global
       mark stack; if we still held the lock down there, that notification would deadlock against
       ourselves, since the mutex is not recursive.  It's also important to release before
       fugc_resume() below, since the collector it creates has to be able to take the lock.  In the
       parent, releasing here is safe even though the world is still stopped: the only threads that
       can take the lock are exited threads inside zgc_* natives, and they need nothing that we are
       still holding.  The child has no other threads at all, so nobody there contends with us. */
    fugc_unlock_locks_after_fork();
    if (verbose)
        pas_log("fork result = %d\n", result);
    if (!result) {
        open_new_log_file_if_necessary();
        /* We're in the child. Make sure that the thread list only contains the current thread and that
           the other threads know that they are dead due to fork. */
        for (thread = filc_first_thread; thread;) {
            filc_thread* next_thread = thread->next_thread;
            thread->prev_thread = NULL;
            thread->next_thread = NULL;
            if (thread != my_thread->carrier) {
                if (!thread->is_stopping) {
#if FILC_HAS_FIBER_CONTEXT
                    /* The libc of the child can reuse the stack of the dead thread. */
                    retire_native_stack_fiber_context(thread);
                    drain_grey_fibers(thread);
#endif /* FILC_HAS_FIBER_CONTEXT */
                    fugc_donate(&thread->mark_stack);
                    stop_thread_allocators(thread->exec);
                }

                /* We can inspect the thread's TLC without any locks, since the thread is dead and
                   stopped. Also, start_thread (and other parts of the runtime) ensure that we only
                   call into libpas while entered - so the fact that we stop the world before
                   forking ensures that the dead thread is definitely not in the middle of a call
                   into libpas. */
                if (thread->tlc_node && thread->tlc_node->version == thread->tlc_node_version)
                    pas_thread_local_cache_destroy_remote_from_node(thread->tlc_node->cache);

                thread->forked = true;
                thread->tid = 0;
                thread->has_initialized = true;
                thread->thread = PAS_NULL_SYSTEM_THREAD_ID;
            }
            if (PAS_COSMO) {
                /* NOTE (cosmo flavor): the yolo fork child runs
                   nsync_waiter_wipe_(), which zeroes the nsync word of every
                   mutex that had a pending waiter at fork() time.  A stopped
                   thread that was reacquiring its own thread lock after a
                   condition wait registers exactly such a waiter, so from the
                   child's perspective this mutex may or may not still appear to
                   be held by us, and cosmo's nsync mutexes panic if we unlock a
                   mutex that does not appear held.  trylock + unlock is balanced
                   in both cases: if the trylock succeeds, the mutex had been
                   wiped underneath us, and the pair leaves it unlocked again; if
                   it fails with EBUSY, we still hold the mutex from the loop
                   above, and the unlock releases that hold.  Either way the
                   mutex ends up unlocked, which is what the child wants, since
                   the dead thread will never contend it again.  In the musl
                   flavor the mutex is always still held here, so we simply
                   unlock it as before. */
                (void)pas_system_mutex_try_lock(&thread->lock);
            }
            pas_system_mutex_unlock(&thread->lock);
            thread = next_thread;
        }
        PAS_ASSERT(my_thread->carrier->has_initialized);
        /* The child now has a different tid than before. */
        my_thread->carrier->tid = gettid();
        my_thread->tid = my_thread->carrier->tid;
        filc_first_thread = my_thread->carrier;
        PAS_ASSERT(filc_first_thread == my_thread->carrier);
        PAS_ASSERT(!filc_first_thread->next_thread);
        PAS_ASSERT(!filc_first_thread->prev_thread);
    } else {
        for (thread = filc_first_thread; thread; thread = thread->next_thread)
            pas_system_mutex_unlock(&thread->lock);
    }
    filc_handshake_lock_unlock();
    filc_thread_list_lock_unlock();
    if (!result)
        filc_sampling_profiler_after_fork_in_child();
    else
        filc_sampling_profiler_after_fork_in_parent();
    filc_resume_the_world();
    fugc_resume();
    pas_scavenger_resume();
    if (verbose)
        pas_log("unblocking signals in fork\n");
    PAS_ASSERT(!pthread_sigmask(SIG_SETMASK, &oldset, NULL));
    filc_enter(my_thread);

    /* Release the baseline global initialization hold, in both the parent and the child. This is
       legal now: we're entered, pas_lock_disallowed is false, we're not holding the handshake or
       thread list locks, and the world is resumed in the parent. It's especially important to
       release in the child: if the child stayed holding the lock, then any thread it creates later
       would deadlock on its first lazy global initialization, since such a thread would not take the
       recursion fast path and the lock word would be stuck at held. The child has no threads that
       contend this lock (the collector and scavenger never touch it), so unlocking there is safe,
       and the unlock's futex wake is a no-op since the child has no waiters. If the fork happened
       from inside a global initializer or ifunc resolver, then this just decrements the depth,
       leaving that section's state exactly as it was in both the parent and the child. */
    unlock_global_initialization(my_thread);

    if (result < 0)
        filc_set_errno(my_errno);
    return result;
}

int filc_native_zsys_waitpid(filc_thread* my_thread, int pid, filc_ptr status_ptr, int options)
{
    if (filc_ptr_ptr(status_ptr))
        filc_check_write(status_ptr, sizeof(int));
    return FILC_SYSCALL(my_thread, waitpid(pid, (int*)filc_ptr_ptr(status_ptr), options));
}

int filc_native_zsys_listen(filc_thread* my_thread, int sockfd, int backlog)
{
    check_fd(sockfd);
    filc_exit(my_thread);
    int result = listen(sockfd, backlog);
    int my_errno = errno;
    filc_enter(my_thread);
    if (result < 0)
        filc_set_errno(my_errno);
    return result;
}

int filc_native_zsys_setsid(filc_thread* my_thread)
{
    filc_exit(my_thread);
    int result = setsid();
    int my_errno = errno;
    filc_enter(my_thread);
    if (result < 0)
        filc_set_errno(my_errno);
    return result;
}

static size_t length_of_null_terminated_ptr_array(filc_ptr array_ptr)
{
    size_t result = 0;
    for (;; result++) {
        if (!filc_ptr_ptr(filc_load_ptr_with_manual_tracking(array_ptr, 0)))
            return result;
        array_ptr = filc_ptr_with_offset(array_ptr, sizeof(void*));
    }
}

char** filc_check_and_get_null_terminated_string_array(filc_thread* my_thread,
                                                       filc_ptr user_array_ptr)
{
    size_t array_length;
    char** array;
    array_length = length_of_null_terminated_ptr_array(user_array_ptr);
    array = (char**)filc_bmalloc_allocate_tmp(
        my_thread, filc_mul_size((array_length + 1), sizeof(char*)));
    (array)[array_length] = NULL;
    size_t index;
    for (index = array_length; index--;) {
        (array)[index] = filc_check_and_get_tmp_str(
            my_thread, filc_load_ptr(my_thread, user_array_ptr, index * sizeof(void*)));
    }
    return array;
}

int filc_native_zsys_execve(filc_thread* my_thread, filc_ptr pathname_ptr, filc_ptr argv_ptr,
                            filc_ptr envp_ptr)
{
    char* pathname = filc_check_and_get_tmp_str(my_thread, pathname_ptr);
    char** argv = filc_check_and_get_null_terminated_string_array(my_thread, argv_ptr);
    char** envp =
        filc_ptr_ptr(envp_ptr)
        ? filc_check_and_get_null_terminated_string_array(my_thread, envp_ptr)
        : NULL;
    filc_exit(my_thread);
    int result = execve(pathname, argv, envp);
    int my_errno = errno;
    filc_enter(my_thread);
    PAS_ASSERT(result == -1);
    filc_set_errno(my_errno);
    return -1;
}

int filc_native_zsys_getppid(filc_thread* my_thread)
{
    filc_exit(my_thread);
    int result = getppid();
    filc_enter(my_thread);
    return result;
}

int filc_native_zsys_chroot(filc_thread* my_thread, filc_ptr path_ptr)
{
    char* path = filc_check_and_get_tmp_str(my_thread, path_ptr);
    filc_exit(my_thread);
    int result = chroot(path);
    int my_errno = errno;
    filc_enter(my_thread);
    if (result < 0)
        filc_set_errno(my_errno);
    return result;
}

int filc_native_zsys_setuid(filc_thread* my_thread, unsigned uid)
{
    filc_exit(my_thread);
    int result = setuid(uid);
    int my_errno = errno;
    filc_enter(my_thread);
    if (result < 0)
        filc_set_errno(my_errno);
    return result;
}

int filc_native_zsys_seteuid(filc_thread* my_thread, unsigned uid)
{
    filc_exit(my_thread);
    int result = seteuid(uid);
    int my_errno = errno;
    filc_enter(my_thread);
    if (result < 0)
        filc_set_errno(my_errno);
    return result;
}

int filc_native_zsys_setreuid(filc_thread* my_thread, unsigned ruid, unsigned euid)
{
    filc_exit(my_thread);
    int result = setreuid(ruid, euid);
    int my_errno = errno;
    filc_enter(my_thread);
    if (result < 0)
        filc_set_errno(my_errno);
    return result;
}

int filc_native_zsys_setgid(filc_thread* my_thread, unsigned gid)
{
    filc_exit(my_thread);
    int result = setgid(gid);
    int my_errno = errno;
    filc_enter(my_thread);
    if (result < 0)
        filc_set_errno(my_errno);
    return result;
}

int filc_native_zsys_setegid(filc_thread* my_thread, unsigned gid)
{
    filc_exit(my_thread);
    int result = setegid(gid);
    int my_errno = errno;
    filc_enter(my_thread);
    if (result < 0)
        filc_set_errno(my_errno);
    return result;
}

int filc_native_zsys_setregid(filc_thread* my_thread, unsigned rgid, unsigned egid)
{
    filc_exit(my_thread);
    int result = setregid(rgid, egid);
    int my_errno = errno;
    filc_enter(my_thread);
    if (result < 0)
        filc_set_errno(my_errno);
    return result;
}

int filc_native_zsys_nanosleep(filc_thread* my_thread, filc_ptr req_ptr, filc_ptr rem_ptr)
{
    if (filc_ptr_ptr(req_ptr))
        filc_check_read(req_ptr, sizeof(struct timespec));
    if (filc_ptr_ptr(rem_ptr))
        filc_check_write(rem_ptr, sizeof(struct timespec));
    return FILC_SYSCALL(my_thread, nanosleep((const struct timespec*)filc_ptr_ptr(req_ptr),
                                             (struct timespec*)filc_ptr_ptr(rem_ptr)));
}

long filc_native_zsys_readlink(filc_thread* my_thread, filc_ptr path_ptr, filc_ptr buf_ptr,
                               size_t bufsize)
{
    char* path = filc_check_and_get_tmp_str(my_thread, path_ptr);
    filc_check_write(buf_ptr, bufsize);
    filc_exit(my_thread);
    long result = readlink(path, (char*)filc_ptr_ptr(buf_ptr), bufsize);
    int my_errno = errno;
    filc_enter(my_thread);
    if (result < 0)
        filc_set_errno(my_errno);
    return result;
}

int filc_native_zsys_chown(filc_thread* my_thread, filc_ptr pathname_ptr, unsigned owner,
                           unsigned group)
{
    char* pathname = filc_check_and_get_tmp_str(my_thread, pathname_ptr);
    return FILC_SYSCALL(my_thread, chown(pathname, owner, group));
}

int filc_native_zsys_lchown(filc_thread* my_thread, filc_ptr pathname_ptr, unsigned owner,
                            unsigned group)
{
    char* pathname = filc_check_and_get_tmp_str(my_thread, pathname_ptr);
    return FILC_SYSCALL(my_thread, lchown(pathname, owner, group));
}

int filc_native_zsys_rename(filc_thread* my_thread, filc_ptr oldname_ptr, filc_ptr newname_ptr)
{
    char* oldname = filc_check_and_get_tmp_str(my_thread, oldname_ptr);
    char* newname = filc_check_and_get_tmp_str(my_thread, newname_ptr);
    filc_exit(my_thread);
    int result = rename(oldname, newname);
    int my_errno = errno;
    filc_enter(my_thread);
    if (result < 0)
        filc_set_errno(my_errno);
    return result;
}

int filc_native_zsys_unlink(filc_thread* my_thread, filc_ptr path_ptr)
{
    char* path = filc_check_and_get_tmp_str(my_thread, path_ptr);
    filc_exit(my_thread);
    int result = unlink(path);
    int my_errno = errno;
    filc_enter(my_thread);
    if (result < 0)
        filc_set_errno(my_errno);
    return result;
}

int filc_native_zsys_link(filc_thread* my_thread, filc_ptr oldname_ptr, filc_ptr newname_ptr)
{
    char* oldname = filc_check_and_get_tmp_str(my_thread, oldname_ptr);
    char* newname = filc_check_and_get_tmp_str(my_thread, newname_ptr);
    filc_exit(my_thread);
    int result = link(oldname, newname);
    int my_errno = errno;
    filc_enter(my_thread);
    if (result < 0)
        filc_set_errno(my_errno);
    return result;
}

static bool from_user_prot(int user_prot, int* prot)
{
    if ((user_prot & PROT_EXEC))
        return false;
    *prot = user_prot;
    return true;
}

static bool from_user_mmap_flags(int user_flags, int* flags)
{
    if ((user_flags & MAP_FIXED))
        return false;
    *flags = user_flags;
    return true;
}

static filc_ptr mmap_error_result(void)
{
    return filc_ptr_forge_invalid((void*)(intptr_t)-1);
}

filc_ptr filc_native_zsys_mmap(filc_thread* my_thread, filc_ptr address, size_t length, int prot,
                               int flags, int fd, long offset)
{
#if PAS_COSMO
    /* APE binaries run on POSIX and Windows from the same file.  On Windows,
       cosmo's mmap cannot reliably honor MAP_FIXED over our own mappings and
       filc_unmap has no way to unmap afterwards (see filc_unmap), so just
       don't support user mmap on Windows at all.  Cosmo on POSIX keeps full
       mmap support. */
    if (filc_running_on_windows())
        filc_internal_panic(NULL, "mmap is not supported on Windows.");
#endif /* PAS_COSMO */
    check_fd(fd);
    static const bool verbose = false;
    if (verbose) {
        pas_log("doing an mmap with address = %p, length = %zu, prot = %d, flags = %d, fd = %d, "
                "offset = %ld.\n", filc_ptr_ptr(address), length, prot, flags, fd, offset);
        filc_thread_dump_stack(my_thread, pas_log_stream);
    }
    length = pas_round_up_to_power_of_2(length, pas_real_page_size());
    if (filc_ptr_ptr(address)) {
        filc_check_write(address, length);
        check_mmap(address);
        if (!(flags & MAP_FIXED)) {
            filc_set_errno(EINVAL);
            return mmap_error_result();
        }
    } else if ((flags & MAP_FIXED)) {
        filc_set_errno(EINVAL);
        return mmap_error_result();
    }
    if ((prot & PROT_EXEC)) {
        filc_set_errno(EINVAL);
        return mmap_error_result();
    }
    if (!(flags & MAP_SHARED) && !(flags & MAP_PRIVATE)) {
        filc_set_errno(EINVAL);
        return mmap_error_result();
    }
    if (!!(flags & MAP_SHARED) && !!(flags & MAP_PRIVATE)) {
        filc_set_errno(EINVAL);
        return mmap_error_result();
    }
    if (!filc_ptr_ptr(address)) {
        address = filc_ptr_create_with_object(
            my_thread, allocate_aligned_impl(
                my_thread, length, pas_real_page_size(), FILC_OBJECT_FLAG_MMAP,
                filc_exit_allowed, NULL));
        flags |= MAP_FIXED;
    }
    if (verbose) {
        pas_log("mapping %p...%p (%zu bytes).\n",
                filc_ptr_ptr(address), (char*)filc_ptr_ptr(address) + length, length);
    }
    filc_exit(my_thread);
    void* raw_result = mmap(filc_ptr_ptr(address), length, prot, flags, fd, offset);
    int my_errno = errno;
    filc_enter(my_thread);
    if (raw_result == (void*)(intptr_t)-1) {
        filc_set_errno(my_errno);
        return mmap_error_result();
    }
    filc_check_write(address, length); /* Make sure someone didn't munmap concurrently. */
    PAS_ASSERT(raw_result);
    PAS_ASSERT(raw_result == filc_ptr_ptr(address));
    return address;
}

void filc_unmap(void* ptr, size_t size)
{
    PAS_ASSERT(pas_is_aligned((uintptr_t)ptr, pas_real_page_size()));
    PAS_ASSERT(pas_is_aligned(size, pas_real_page_size()));
    if (!size)
        return;
#if PAS_COSMO
    /* There is no correct way to unmap on cosmo-Windows: the NT mmap
       implementation backs fixed mappings with VirtualAlloc, which refuses
       to reserve pages that are already committed, and the range may span
       several cosmo-tracked maps after the GC's own decommits split them.
       Zeroing the pages instead would corrupt file mappings, and mmap itself
       is not supported on Windows (see filc_native_zsys_mmap), so nothing
       should ever route here on Windows: the GC's decommits go through
       pas_page_malloc's own mmap/munmap, and the zsys forwarders that reach
       filc_unmap (munmap, shmdt, mremap) cannot hand us a Windows mapping. */
    PAS_ASSERT(!filc_running_on_windows());
#endif /* PAS_COSMO */
    void* result_ptr = mmap(ptr, size,
                            PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANON | MAP_FIXED,
                            -1, 0);
    PAS_ASSERT(result_ptr == ptr);
}

int filc_native_zsys_munmap(filc_thread* my_thread, filc_ptr address, size_t length)
{
    static const bool verbose = false;
    if (!length)
        return 0;
    length = pas_round_up_to_power_of_2(length, pas_real_page_size());
    filc_check_write(address, length);
    check_mmap(address);
    if (!pas_is_aligned((uintptr_t)filc_ptr_ptr(address), pas_real_page_size())) {
        filc_set_errno(EINVAL);
        return -1;
    }
    if (verbose) {
        pas_log("unmapping %p...%p (%zu bytes).\n",
                filc_ptr_ptr(address), (char*)filc_ptr_ptr(address) + length, length);
    }
    if (filc_ptr_ptr(address) == filc_ptr_lower(address) &&
        length == filc_ptr_available(address))
        filc_free(filc_ptr_object(address));
    filc_exit(my_thread);
    filc_unmap(filc_ptr_ptr(address), length);
    filc_enter(my_thread);
    return 0;
}

int filc_native_zsys_ftruncate(filc_thread* my_thread, int fd, long length)
{
    check_fd(fd);
    filc_exit(my_thread);
    int result = ftruncate(fd, length);
    int my_errno = errno;
    filc_enter(my_thread);
    if (result < 0)
        filc_set_errno(my_errno);
    return result;
}

filc_ptr filc_native_zsys_getcwd(filc_thread* my_thread, filc_ptr buf_ptr, size_t size)
{
    FILC_CHECK(filc_ptr_ptr(buf_ptr),
               NULL,
               "buffer passed to zsys_getcwd must not be NULL.");
    FILC_CHECK(size,
               NULL,
               "size passed to zsys_getcwd must not be 0.");
    filc_check_write(buf_ptr, size);
    filc_exit(my_thread);
    char* result = getcwd((char*)filc_ptr_ptr(buf_ptr), size);
    int my_errno = errno;
    filc_enter(my_thread);
    PAS_ASSERT(!result || result == (char*)filc_ptr_ptr(buf_ptr));
    if (!result)
        filc_set_errno(my_errno);
    if (!result)
        return filc_ptr_forge_null();
    return buf_ptr;
}

int filc_native_zsys_faccessat(filc_thread* my_thread, int dirfd, filc_ptr pathname_ptr, int mode,
                               int flags)
{
    check_fd(dirfd);
    char* pathname = filc_check_and_get_tmp_str(my_thread, pathname_ptr);
    filc_exit(my_thread);
    int result = faccessat(dirfd, pathname, mode, flags);
    int my_errno = errno;
    filc_enter(my_thread);
    if (result < 0)
        filc_set_errno(my_errno);
    return result;
}

int filc_native_zsys_sigwait(filc_thread* my_thread, filc_ptr sigmask_ptr, filc_ptr sig_ptr)
{
    filc_check_user_sigset(sigmask_ptr, filc_read_access);
    sigset_t sigmask;
    filc_from_user_sigset((sigset_t*)filc_ptr_ptr(sigmask_ptr), &sigmask);
    filc_exit(my_thread);
    int signum;
    int result = sigwait(&sigmask, &signum);
    filc_enter(my_thread);
    if (result)
        return result;
    filc_check_write(sig_ptr, sizeof(int));
    *(int*)filc_ptr_ptr(sig_ptr) = signum;
    return 0;
}

int filc_native_zsys_fsync(filc_thread* my_thread, int fd)
{
    check_fd(fd);
    filc_exit(my_thread);
    int result = fsync(fd);
    int my_errno = errno;
    filc_enter(my_thread);
    PAS_ASSERT(!result || result == -1);
    if (result < 0)
        filc_set_errno(my_errno);
    return result;
}

int filc_native_zsys_shutdown(filc_thread* my_thread, int fd, int user_how)
{
    check_fd(fd);
    int how;
    how = user_how;
    filc_exit(my_thread);
    int result = shutdown(fd, how);
    int my_errno = errno;
    filc_enter(my_thread);
    PAS_ASSERT(!result || result == -1);
    if (result < 0)
        filc_set_errno(my_errno);
    return result;
}

int filc_native_zsys_rmdir(filc_thread* my_thread, filc_ptr path_ptr)
{
    char* path = filc_check_and_get_tmp_str(my_thread, path_ptr);
    filc_exit(my_thread);
    int result = rmdir(path);
    int my_errno = errno;
    filc_enter(my_thread);
    PAS_ASSERT(!result || result == -1);
    if (result < 0)
        filc_set_errno(my_errno);
    return result;
}

int filc_native_zsys_futimens(filc_thread* my_thread, int fd, filc_ptr times_ptr)
{
    check_fd(fd);
    if (filc_ptr_ptr(times_ptr))
        filc_check_read(times_ptr, sizeof(struct timespec) * 2);
    return FILC_SYSCALL(my_thread, futimens(fd, (const struct timespec*)filc_ptr_ptr(times_ptr)));
}

int filc_native_zsys_utimensat(filc_thread* my_thread, int dirfd, filc_ptr path_ptr,
                               filc_ptr times_ptr, int flags)
{
    check_fd(dirfd);
    char* path = filc_check_and_get_tmp_str(my_thread, path_ptr);
    if (filc_ptr_ptr(times_ptr))
        filc_check_read(times_ptr, sizeof(struct timespec) * 2);
    return FILC_SYSCALL(my_thread, utimensat(dirfd, path,
                                             (const struct timespec*)filc_ptr_ptr(times_ptr), flags));
}

int filc_native_zsys_fchown(filc_thread* my_thread, int fd, unsigned uid, unsigned gid)
{
    check_fd(fd);
    return FILC_SYSCALL(my_thread, fchown(fd, uid, gid));
}

int filc_native_zsys_fchownat(filc_thread* my_thread, int fd, filc_ptr pathname_ptr, unsigned uid,
                              unsigned gid, int flags)
{
    check_fd(fd);
    char* pathname = filc_check_and_get_tmp_str(my_thread, pathname_ptr);
    return FILC_SYSCALL(my_thread, fchownat(fd, pathname, uid, gid, flags));
}

int filc_native_zsys_fchdir(filc_thread* my_thread, int fd)
{
    check_fd(fd);
    filc_exit(my_thread);
    int result = fchdir(fd);
    int my_errno = errno;
    filc_enter(my_thread);
    PAS_ASSERT(!result || result == -1);
    if (result < 0)
        filc_set_errno(my_errno);
    return result;
}

void filc_native_zsys_sync(filc_thread* my_thread)
{
    filc_exit(my_thread);
    sync();
    filc_enter(my_thread);
}

int filc_native_zsys_access(filc_thread* my_thread, filc_ptr path_ptr, int mode)
{
    char* path = filc_check_and_get_tmp_str(my_thread, path_ptr);
    return FILC_SYSCALL(my_thread, access(path, mode));
}

int filc_native_zsys_symlink(filc_thread* my_thread, filc_ptr oldname_ptr, filc_ptr newname_ptr)
{
    char* oldname = filc_check_and_get_tmp_str(my_thread, oldname_ptr);
    char* newname = filc_check_and_get_tmp_str(my_thread, newname_ptr);
    filc_exit(my_thread);
    int result = symlink(oldname, newname);
    int my_errno = errno;
    filc_enter(my_thread);
    if (result < 0)
        filc_set_errno(my_errno);
    return result;
}

int filc_native_zsys_mprotect(filc_thread* my_thread, filc_ptr addr_ptr, size_t len, int user_prot)
{
    int prot;
    if (!from_user_prot(user_prot, &prot)) {
        filc_set_errno(EINVAL);
        return -1;
    }
    filc_check_write(addr_ptr, len);
    check_mmap(addr_ptr);
    filc_exit(my_thread);
    int result = mprotect(filc_ptr_ptr(addr_ptr), len, prot);
    int my_errno = errno;
    filc_enter(my_thread);
    PAS_ASSERT(!result || result == -1);
    if (result < 0)
        filc_set_errno(my_errno);
    return result;
}

int filc_native_zsys_getgroups(filc_thread* my_thread, int size, filc_ptr list_ptr)
{
    size_t total_size;
    FILC_CHECK(
        !pas_mul_uintptr_overflow(sizeof(unsigned), size, &total_size),
        NULL,
        "size argument too big, causes overflow; size = %d.",
        size);
    filc_check_write(list_ptr, total_size);
    filc_exit(my_thread);
    PAS_ASSERT(sizeof(gid_t) == sizeof(unsigned));
    int result = getgroups(size, (gid_t*)filc_ptr_ptr(list_ptr));
    int my_errno = errno;
    filc_enter(my_thread);
    if (result < 0)
        filc_set_errno(my_errno);
    return result;
}

int filc_native_zsys_getpgrp(filc_thread* my_thread)
{
    filc_exit(my_thread);
    int result = getpgrp();
    filc_enter(my_thread);
    return result;
}

int filc_native_zsys_getpgid(filc_thread* my_thread, int pid)
{
    filc_exit(my_thread);
    int result = getpgid(pid);
    int my_errno = errno;
    filc_enter(my_thread);
    if (result == -1)
        filc_set_errno(my_errno);
    return result;
}

int filc_native_zsys_setpgid(filc_thread* my_thread, int pid, int pgrp)
{
    filc_exit(my_thread);
    int result = setpgid(pid, pgrp);
    int my_errno = errno;
    filc_enter(my_thread);
    PAS_ASSERT(!result || result == -1);
    if (result < 0)
        filc_set_errno(my_errno);
    return result;
}

long filc_native_zsys_pread(filc_thread* my_thread, int fd, filc_ptr buf_ptr, size_t nbytes,
                            long offset)
{
    check_fd(fd);
    filc_check_write(buf_ptr, nbytes);
    return FILC_SYSCALL(my_thread, pread(fd, filc_ptr_ptr(buf_ptr), nbytes, offset));
}

long filc_native_zsys_preadv(filc_thread* my_thread, int fd, filc_ptr user_iov_ptr, int iovcnt,
                             long offset)
{
    check_fd(fd);
    struct iovec* iov = filc_prepare_iovec(my_thread, user_iov_ptr, iovcnt,
                                           filc_extended_write_access);
    return FILC_SYSCALL(my_thread, preadv(fd, iov, iovcnt, offset));
}

long filc_native_zsys_pwrite(filc_thread* my_thread, int fd, filc_ptr buf_ptr, size_t nbytes,
                             long offset)
{
    check_fd(fd);
    filc_check_read(buf_ptr, nbytes);
    return FILC_SYSCALL(my_thread, pwrite(fd, filc_ptr_ptr(buf_ptr), nbytes, offset));
}

long filc_native_zsys_pwritev(filc_thread* my_thread, int fd, filc_ptr user_iov_ptr, int iovcnt,
                              long offset)
{
    check_fd(fd);
    struct iovec* iov = filc_prepare_iovec(my_thread, user_iov_ptr, iovcnt,
                                           filc_extended_read_access);
    return FILC_SYSCALL(my_thread, pwritev(fd, iov, iovcnt, offset));
}

int filc_native_zsys_getsid(filc_thread* my_thread, int pid)
{
    return FILC_SYSCALL(my_thread, getsid(pid));
}

static int mlock_impl(filc_thread* my_thread, filc_ptr addr_ptr, size_t len,
                      int (*actual_mlock)(const void*, size_t))
{
    /* Only check the pointer if len is not zero. If len is zero, still make the syscall, because I am
       guessing someone might do this to check capabilities. */
    if (len) {
        filc_check_access(addr_ptr, len, filc_read_access);
        filc_object* object = filc_ptr_object(addr_ptr);
        PAS_ASSERT(object);
        if (!(filc_object_get_flags(object) & FILC_OBJECT_FLAG_MMAP)) {
            /* mlock on memory that was not mmapped returns an error instead of panicking.  Linux says
               that this errno is ENOMEM.  See https://github.com/pizlonator/fil-c/issues/329. */
            filc_set_errno(ENOMEM);
            return -1;
        }
    }
    return FILC_SYSCALL(my_thread, actual_mlock(filc_ptr_ptr(addr_ptr), len));
}

int filc_native_zsys_mlock(filc_thread* my_thread, filc_ptr addr_ptr, size_t len)
{
    return mlock_impl(my_thread, addr_ptr, len, mlock);
}

int filc_native_zsys_munlock(filc_thread* my_thread, filc_ptr addr_ptr, size_t len)
{
    return mlock_impl(my_thread, addr_ptr, len, munlock);
}

int filc_native_zsys_mlockall(filc_thread* my_thread, int flags)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(flags);
    filc_internal_panic(NULL, "mlockall not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    return FILC_SYSCALL(my_thread, mlockall(flags));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_munlockall(filc_thread* my_thread)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    filc_internal_panic(NULL, "munlockall not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    return FILC_SYSCALL(my_thread, munlockall());
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_sigpending(filc_thread* my_thread, filc_ptr set_ptr)
{
    sigset_t set;
    if (FILC_SYSCALL(my_thread, sigpending(&set)) < 0)
        return -1;
    filc_check_user_sigset(set_ptr, filc_write_access);
    filc_to_user_sigset(&set, (sigset_t*)filc_ptr_ptr(set_ptr));
    return 0;
}

int filc_native_zsys_truncate(filc_thread* my_thread, filc_ptr path_ptr, long length)
{
    char* path = filc_check_and_get_tmp_str(my_thread, path_ptr);
    return FILC_SYSCALL(my_thread, truncate(path, length));
}

int filc_native_zsys_linkat(filc_thread* my_thread, int fd1, filc_ptr path1_ptr, int fd2,
                            filc_ptr path2_ptr, int flags)
{
    check_fd(fd1);
    check_fd(fd2);
    char* path1 = filc_check_and_get_tmp_str(my_thread, path1_ptr);
    char* path2 = filc_check_and_get_tmp_str(my_thread, path2_ptr);
    return FILC_SYSCALL(my_thread, linkat(fd1, path1, fd2, path2, flags));
}

int filc_native_zsys_chmod(filc_thread* my_thread, filc_ptr pathname_ptr, unsigned mode)
{
    char* pathname = filc_check_and_get_tmp_str(my_thread, pathname_ptr);
    return FILC_SYSCALL(my_thread, chmod(pathname, mode));
}

int filc_native_zsys_lchmod(filc_thread* my_thread, filc_ptr pathname_ptr, unsigned mode)
{
    char* pathname = filc_check_and_get_tmp_str(my_thread, pathname_ptr);
    return FILC_SYSCALL(my_thread, lchmod(pathname, mode));
}

int filc_native_zsys_fchmod(filc_thread* my_thread, int fd, unsigned mode)
{
    check_fd(fd);
    return FILC_SYSCALL(my_thread, fchmod(fd, mode));
}

int filc_native_zsys_mkfifo(filc_thread* my_thread, filc_ptr path_ptr, unsigned mode)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(path_ptr);
    PAS_UNUSED_PARAM(mode);
    filc_internal_panic(NULL, "mkfifo not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    char* path = filc_check_and_get_tmp_str(my_thread, path_ptr);
    return FILC_SYSCALL(my_thread, mkfifo(path, mode));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_mkdirat(filc_thread* my_thread, int dirfd, filc_ptr pathname_ptr,
                             unsigned mode)
{
    check_fd(dirfd);
    char* pathname = filc_check_and_get_tmp_str(my_thread, pathname_ptr);
    return FILC_SYSCALL(my_thread, mkdirat(dirfd, pathname, mode));
}

int filc_native_zsys_mkdir(filc_thread* my_thread, filc_ptr pathname_ptr, unsigned mode)
{
    char* pathname = filc_check_and_get_tmp_str(my_thread, pathname_ptr);
    return FILC_SYSCALL(my_thread, mkdir(pathname, mode));
}

int filc_native_zsys_fchmodat(filc_thread* my_thread, int fd, filc_ptr path_ptr, unsigned mode,
                              int flag)
{
    check_fd(fd);
    char* path = filc_check_and_get_tmp_str(my_thread, path_ptr);
    return FILC_SYSCALL(my_thread, fchmodat(fd, path, mode, flag));
}

int filc_native_zsys_unlinkat(filc_thread* my_thread, int dirfd, filc_ptr path_ptr, int flag)
{
    check_fd(dirfd);
    char* path = filc_check_and_get_tmp_str(my_thread, path_ptr);
    return FILC_SYSCALL(my_thread, unlinkat(dirfd, path, flag));
}

void filc_from_user_sigset(sigset_t* user_sigset,
                           sigset_t* sigset)
{
    memcpy(sigset, user_sigset, sizeof(sigset_t));
    unsigned index;
    for (index = num_libc_internal_signals; index--;)
        PAS_ASSERT(!sigdelsetyolo(sigset, libc_internal_signals[index]));
}

void filc_to_user_sigset(sigset_t* sigset, sigset_t* user_sigset)
{
    memcpy(user_sigset, sigset, sizeof(sigset_t));
}

typedef struct {
    int fd;
    int request;
    int result;
} ioctl_data;

static void ioctl_callback(void* guarded_arg, void* user_arg)
{
    ioctl_data* data = (ioctl_data*)user_arg;
    data->result = ioctl(data->fd, data->request, guarded_arg);
}

int filc_native_zsys_ioctl(filc_thread* my_thread, int fd, int request, filc_cc_cursor* args)
{
    check_fd(fd);
    filc_ptr arg_ptr;
    if (filc_cc_cursor_has_next(args, sizeof(void*)))
        arg_ptr = filc_cc_cursor_get_next_ptr(my_thread, args);
    else
        arg_ptr = filc_ptr_forge_null();

    ioctl_data data;
    data.fd = fd;
    data.request = request;
    filc_call_syscall_with_guarded_ptr(my_thread, arg_ptr, ioctl_callback, &data);
    return data.result;
}

int filc_native_zsys_socket(filc_thread* my_thread, int domain, int type, int protocol)
{
    filc_exit(my_thread);
    int result = socket(domain, type, protocol);
    int my_errno = errno;
    filc_enter(my_thread);
    if (result < 0)
        filc_set_errno(my_errno);
    return result;
}

int filc_native_zsys_setsockopt(filc_thread* my_thread, int sockfd, int level, int optname,
                                filc_ptr optval_ptr, unsigned optlen)
{
    check_fd(sockfd);
    filc_check_read(optval_ptr, optlen);
    filc_exit(my_thread);
    int result = setsockopt(sockfd, level, optname, filc_ptr_ptr(optval_ptr), optlen);
    int my_errno = errno;
    filc_enter(my_thread);
    if (result < 0)
        filc_set_errno(my_errno);
    return result;
}

int filc_native_zsys_bind(filc_thread* my_thread, int sockfd, filc_ptr addr_ptr, unsigned addrlen)
{
    check_fd(sockfd);
    filc_check_read(addr_ptr, addrlen);
    filc_exit(my_thread);
    int result = bind(sockfd, (const struct sockaddr*)filc_ptr_ptr(addr_ptr), addrlen);
    int my_errno = errno;
    filc_enter(my_thread);
    if (result < 0)
        filc_set_errno(my_errno);
    return result;
}

int filc_native_zsys_connect(filc_thread* my_thread, int sockfd, filc_ptr addr_ptr, unsigned addrlen)
{
    check_fd(sockfd);
    filc_check_read(addr_ptr, addrlen);
    filc_exit(my_thread);
    int result = connect(sockfd, (const struct sockaddr*)filc_ptr_ptr(addr_ptr), addrlen);
    int my_errno = errno;
    filc_enter(my_thread);
    if (result < 0)
        filc_set_errno(my_errno);
    return result;
}

int filc_native_zsys_getsockname(filc_thread* my_thread, int sockfd, filc_ptr addr_ptr,
                                 filc_ptr addrlen_ptr)
{
    check_fd(sockfd);
    filc_check_write(addrlen_ptr, sizeof(unsigned));
    unsigned addrlen = *(unsigned*)filc_ptr_ptr(addrlen_ptr);

    filc_check_write(addr_ptr, addrlen);

    filc_exit(my_thread);
    int result = getsockname(sockfd, (struct sockaddr*)filc_ptr_ptr(addr_ptr), &addrlen);
    int my_errno = errno;
    filc_enter(my_thread);

    if (result < 0)
        filc_set_errno(my_errno);
    else
        *(unsigned*)filc_ptr_ptr(addrlen_ptr) = addrlen;
    return result;
}

int filc_native_zsys_getsockopt(filc_thread* my_thread, int sockfd, int level, int optname,
                                filc_ptr optval_ptr, filc_ptr optlen_ptr)
{
    check_fd(sockfd);
    filc_check_write(optlen_ptr, sizeof(unsigned));
    unsigned optlen = *(unsigned*)filc_ptr_ptr(optlen_ptr);

    filc_check_write(optval_ptr, optlen);

    filc_exit(my_thread);
    int result = getsockopt(sockfd, level, optname, filc_ptr_ptr(optval_ptr), &optlen);
    int my_errno = errno;
    filc_enter(my_thread);

    if (result < 0)
        filc_set_errno(my_errno);
    else
        *(unsigned*)filc_ptr_ptr(optlen_ptr) = optlen;
    return result;
}

int filc_native_zsys_getpeername(filc_thread* my_thread, int sockfd, filc_ptr addr_ptr,
                                 filc_ptr addrlen_ptr)
{
    check_fd(sockfd);
    filc_check_write(addrlen_ptr, sizeof(unsigned));
    unsigned addrlen = *(unsigned*)filc_ptr_ptr(addrlen_ptr);

    filc_check_write(addr_ptr, addrlen);

    filc_exit(my_thread);
    int result = getpeername(sockfd, (struct sockaddr*)filc_ptr_ptr(addr_ptr), &addrlen);
    int my_errno = errno;
    filc_enter(my_thread);

    if (result < 0)
        filc_set_errno(my_errno);
    else
        *(unsigned*)filc_ptr_ptr(addrlen_ptr) = addrlen;
    return result;
}

ssize_t filc_native_zsys_sendto(filc_thread* my_thread, int sockfd, filc_ptr buf_ptr, size_t len,
                                int flags, filc_ptr addr_ptr, unsigned addrlen)
{
    check_fd(sockfd);
    filc_check_read(buf_ptr, len);
    filc_check_read(addr_ptr, addrlen);
    filc_exit(my_thread);
    int result = sendto(sockfd, filc_ptr_ptr(buf_ptr), len, flags,
                        (const struct sockaddr*)filc_ptr_ptr(addr_ptr), addrlen);
    int my_errno = errno;
    filc_enter(my_thread);
    if (result < 0)
        filc_set_errno(my_errno);
    return result;
}

static bool handle_returned_addr(filc_thread* my_thread, filc_ptr addr_ptr, filc_ptr addrlen_ptr,
                                 unsigned** addrlen)
{
    if (filc_ptr_ptr(addrlen_ptr)) {
        *addrlen = (unsigned int*)filc_bmalloc_allocate_tmp(my_thread, sizeof(unsigned));
        filc_check_write(addrlen_ptr, sizeof(unsigned));
        **addrlen = *(unsigned*)filc_ptr_ptr(addrlen_ptr);
        filc_check_write(addr_ptr, **addrlen);
        return true;
    }

    if (filc_ptr_ptr(addr_ptr)) {
        filc_set_errno(EINVAL);
        return false;
    }

    *addrlen = NULL;
    return true;
}

ssize_t filc_native_zsys_recvfrom(filc_thread* my_thread, int sockfd, filc_ptr buf_ptr, size_t len,
                                  int flags, filc_ptr addr_ptr, filc_ptr addrlen_ptr)
{
    check_fd(sockfd);
    filc_check_write(buf_ptr, len);
    unsigned* addrlen;
    if (!handle_returned_addr(my_thread, addr_ptr, addrlen_ptr, &addrlen))
        return -1;
    PAS_ASSERT(!!addrlen == !!filc_ptr_ptr(addr_ptr));
    /* cosmo's recvfrom() wrapper writes through the address-size pointer
       unconditionally when the kernel reports a zero-length address (which
       happens for TCP), so it cannot be handed a NULL even when the caller
       did not ask for the address.  Pass scratch storage in that case; the
       musl flavor's recvfrom() does not need this, but does not mind it. */
    struct sockaddr_storage scratch_addr;
    socklen_t scratch_len = 0;
    struct sockaddr* out_addr;
    socklen_t* out_len;
    if (addrlen) {
        out_addr = (struct sockaddr*)filc_ptr_ptr(addr_ptr);
        out_len = (socklen_t*)addrlen;
    } else {
        out_addr = (struct sockaddr*)&scratch_addr;
        out_len = &scratch_len;
    }
    filc_exit(my_thread);
    int result = recvfrom(sockfd, filc_ptr_ptr(buf_ptr), len, flags, out_addr, out_len);
    int my_errno = errno;
    filc_enter(my_thread);
    if (result < 0)
        filc_set_errno(my_errno);
    else if (addrlen)
        *(unsigned*)filc_ptr_ptr(addrlen_ptr) = *out_len;
    return result;
}

int filc_native_zsys_accept(filc_thread* my_thread, int sockfd, filc_ptr addr_ptr,
                            filc_ptr addrlen_ptr)
{
    check_fd(sockfd);
    unsigned* addrlen;
    if (!handle_returned_addr(my_thread, addr_ptr, addrlen_ptr, &addrlen))
        return -1;
    filc_exit(my_thread);
    int result = accept(sockfd, (struct sockaddr*)filc_ptr_ptr(addr_ptr), addrlen);
    int my_errno = errno;
    filc_enter(my_thread);
    if (result < 0)
        filc_set_errno(my_errno);
    else if (addrlen)
        *(unsigned*)filc_ptr_ptr(addrlen_ptr) = *addrlen;
    return result;
}

int filc_native_zsys_accept4(filc_thread* my_thread, int sockfd, filc_ptr addr_ptr,
                             filc_ptr addrlen_ptr, int flg)
{
    check_fd(sockfd);
    unsigned* addrlen;
    if (!handle_returned_addr(my_thread, addr_ptr, addrlen_ptr, &addrlen))
        return -1;
    filc_exit(my_thread);
    int result = accept4(sockfd, (struct sockaddr*)filc_ptr_ptr(addr_ptr), addrlen, flg);
    int my_errno = errno;
    filc_enter(my_thread);
    if (result < 0)
        filc_set_errno(my_errno);
    else if (addrlen)
        *(unsigned*)filc_ptr_ptr(addrlen_ptr) = *addrlen;
    return result;
}

int filc_native_zsys_socketpair(filc_thread* my_thread, int domain, int type, int protocol,
                                filc_ptr sv_ptr)
{
    filc_check_write(sv_ptr, sizeof(int) * 2);
    filc_exit(my_thread);
    int result = socketpair(domain, type, protocol, (int*)filc_ptr_ptr(sv_ptr));
    int my_errno = errno;
    filc_enter(my_thread);
    if (result < 0)
        filc_set_errno(my_errno);
    return result;
}

static void check_msghdr(filc_ptr ptr, filc_access_kind access_kind)
{
    filc_check_access(ptr, sizeof(struct msghdr), access_kind);
}

static void from_user_msghdr_base(filc_thread* my_thread, filc_ptr user_msghdr_ptr,
                                  struct msghdr* msghdr, filc_access_kind access_kind)
{
    struct msghdr* user_msghdr = (struct msghdr*)filc_ptr_ptr(user_msghdr_ptr);
    
    pas_zero_memory(msghdr, sizeof(struct msghdr));

    size_t iovlen = user_msghdr->msg_iovlen;
    msghdr->msg_iov = filc_prepare_iovec(
        my_thread, filc_load_ptr_at(my_thread, user_msghdr_ptr, &user_msghdr->msg_iov), iovlen,
        (filc_extended_access_kind)access_kind);
    msghdr->msg_iovlen = iovlen;

    msghdr->msg_flags = user_msghdr->msg_flags;
}

static void from_user_msghdr_impl(filc_thread* my_thread, filc_ptr user_msghdr_ptr,
                                  struct msghdr* msghdr, filc_access_kind access_kind)
{
    from_user_msghdr_base(my_thread, user_msghdr_ptr, msghdr, access_kind);

    struct msghdr* user_msghdr = (struct msghdr*)filc_ptr_ptr(user_msghdr_ptr);
    
    unsigned msg_namelen = user_msghdr->msg_namelen;
    if (msg_namelen) {
        filc_ptr msg_name = filc_load_ptr_at(my_thread, user_msghdr_ptr, &user_msghdr->msg_name);
        filc_check_access(msg_name, msg_namelen, access_kind);
        msghdr->msg_name = filc_ptr_ptr(msg_name);
        msghdr->msg_namelen = msg_namelen;
    }

    unsigned user_controllen = user_msghdr->msg_controllen;
    if (user_controllen) {
        filc_ptr user_control = filc_load_ptr_at(my_thread, user_msghdr_ptr,
                                                 &user_msghdr->msg_control);
        filc_check_access(user_control, user_controllen, access_kind);
        msghdr->msg_control = filc_ptr_ptr(user_control);
        msghdr->msg_controllen = user_controllen;
    }
}

static void from_user_msghdr_for_send(filc_thread* my_thread, filc_ptr user_msghdr_ptr,
                                      struct msghdr* msghdr)
{
    from_user_msghdr_impl(my_thread, user_msghdr_ptr, msghdr, filc_read_access);
}

static void from_user_msghdr_for_recv(filc_thread* my_thread, filc_ptr user_msghdr_ptr,
                                      struct msghdr* msghdr)
{
    from_user_msghdr_impl(my_thread, user_msghdr_ptr, msghdr, filc_write_access);
}

static void to_user_msghdr_for_recv(struct msghdr* msghdr, filc_ptr user_msghdr_ptr)
{
    struct msghdr* user_msghdr = (struct msghdr*)filc_ptr_ptr(user_msghdr_ptr);
    
    user_msghdr->msg_namelen = msghdr->msg_namelen;
    user_msghdr->msg_controllen = msghdr->msg_controllen;
    user_msghdr->msg_flags = msghdr->msg_flags;
}

ssize_t filc_native_zsys_sendmsg(filc_thread* my_thread, int sockfd, filc_ptr msg_ptr, int flags)
{
    check_fd(sockfd);
    static const bool verbose = false;
    
    if (verbose)
        pas_log("In sendmsg\n");

    check_msghdr(msg_ptr, filc_read_access);
    struct msghdr msg;
    from_user_msghdr_for_send(my_thread, msg_ptr, &msg);
    if (verbose)
        pas_log("Got this far\n");
    filc_exit(my_thread);
    if (verbose)
        pas_log("Actually doing sendmsg\n");
    ssize_t result = sendmsg(sockfd, &msg, flags);
    int my_errno = errno;
    if (verbose)
        pas_log("sendmsg result = %ld\n", (long)result);
    filc_enter(my_thread);
    if (result < 0)
        filc_set_errno(my_errno);
    return result;
}

ssize_t filc_native_zsys_recvmsg(filc_thread* my_thread, int sockfd, filc_ptr msg_ptr, int flags)
{
    check_fd(sockfd);
    static const bool verbose = false;

    check_msghdr(msg_ptr, filc_write_access);
    struct msghdr msg;
    from_user_msghdr_for_recv(my_thread, msg_ptr, &msg);
    filc_exit(my_thread);
    if (verbose) {
        pas_log("Actually doing recvmsg\n");
        pas_log("msg.msg_iov = %p\n", msg.msg_iov);
        pas_log("msg.msg_iovlen = %zu\n", (size_t)msg.msg_iovlen);
        size_t index;
        for (index = 0; index < (size_t)msg.msg_iovlen; ++index)
            pas_log("msg.msg_iov[%zu].iov_len = %zu\n", index, msg.msg_iov[index].iov_len);
    }
    ssize_t result = recvmsg(sockfd, &msg, flags);
    int my_errno = errno;
    if (verbose)
        pas_log("recvmsg result = %ld\n", (long)result);
    filc_enter(my_thread);
    if (result < 0) {
        if (verbose)
            pas_log("recvmsg failed: %s\n", strerror(errno));
        filc_set_errno(my_errno);
    } else {
        check_msghdr(msg_ptr, filc_write_access);
        to_user_msghdr_for_recv(&msg, msg_ptr);
    }
    return result;
}

int filc_native_zsys_sendmmsg(filc_thread* my_thread, int sockfd, filc_ptr msgvec_ptr, unsigned vlen,
                              int flags)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(sockfd);
    PAS_UNUSED_PARAM(msgvec_ptr);
    PAS_UNUSED_PARAM(vlen);
    PAS_UNUSED_PARAM(flags);
    filc_internal_panic(NULL, "sendmmsg not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    check_fd(sockfd);
    static const bool verbose = false;
    
    if (verbose)
        pas_log("In sendmsg\n");

    filc_check_write(msgvec_ptr, filc_mul_size(sizeof(struct mmsghdr), vlen));
    struct mmsghdr* user_msgvec = (struct mmsghdr*)filc_ptr_ptr(msgvec_ptr);
    struct mmsghdr* msgvec = (struct mmsghdr*)filc_bmalloc_allocate_tmp(
        my_thread, filc_mul_size(sizeof(struct mmsghdr), vlen));
    unsigned index;
    for (index = vlen; index--;) {
        from_user_msghdr_for_send(
            my_thread, filc_ptr_with_ptr(msgvec_ptr, &user_msgvec[index].msg_hdr),
            &msgvec[index].msg_hdr);
    }
    if (verbose)
        pas_log("Got this far\n");
    filc_exit(my_thread);
    if (verbose)
        pas_log("Actually doing sendmsg\n");
    int result = sendmmsg(sockfd, msgvec, vlen, flags);
    int my_errno = errno;
    if (verbose)
        pas_log("sendmsg result = %ld\n", (long)result);
    filc_enter(my_thread);
    if (result < 0)
        filc_set_errno(my_errno);
    else {
        filc_check_write(msgvec_ptr, filc_mul_size(sizeof(struct mmsghdr), vlen));
        for (index = vlen; index--;)
            user_msgvec[index].msg_len = msgvec[index].msg_len;
    }
    return result;
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_recvmmsg(filc_thread* my_thread, int sockfd, filc_ptr msgvec_ptr, unsigned vlen,
                              int flags, filc_ptr timeout_ptr)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(sockfd);
    PAS_UNUSED_PARAM(msgvec_ptr);
    PAS_UNUSED_PARAM(vlen);
    PAS_UNUSED_PARAM(flags);
    PAS_UNUSED_PARAM(timeout_ptr);
    filc_internal_panic(NULL, "recvmmsg not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    check_fd(sockfd);
    static const bool verbose = false;

    if (filc_ptr_ptr(timeout_ptr))
        filc_check_write(timeout_ptr, sizeof(struct timespec));

    filc_check_write(msgvec_ptr, filc_mul_size(sizeof(struct mmsghdr), vlen));
    struct mmsghdr* user_msgvec = (struct mmsghdr*)filc_ptr_ptr(msgvec_ptr);
    struct mmsghdr* msgvec = (struct mmsghdr*)filc_bmalloc_allocate_tmp(
        my_thread, filc_mul_size(sizeof(struct mmsghdr), vlen));
    unsigned index;
    for (index = vlen; index--;) {
        from_user_msghdr_for_recv(
            my_thread, filc_ptr_with_ptr(msgvec_ptr, &user_msgvec[index].msg_hdr),
            &msgvec[index].msg_hdr);
    }
    filc_exit(my_thread);
    if (verbose)
        pas_log("Actually doing recvmmsg\n");
    int result = recvmmsg(sockfd, msgvec, vlen, flags, (struct timespec*)filc_ptr_ptr(timeout_ptr));
    int my_errno = errno;
    if (verbose)
        pas_log("recvmsg result = %ld\n", (long)result);
    filc_enter(my_thread);
    if (result < 0) {
        if (verbose)
            pas_log("recvmsg failed: %s\n", strerror(errno));
        filc_set_errno(my_errno);
    } else {
        filc_check_write(msgvec_ptr, filc_mul_size(sizeof(struct mmsghdr), vlen));
        for (index = vlen; index--;) {
            user_msgvec[index].msg_len = msgvec[index].msg_len;
            to_user_msghdr_for_recv(
                &msgvec[index].msg_hdr, filc_ptr_with_ptr(msgvec_ptr, &user_msgvec[index].msg_hdr));
        }
    }
    return result;
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_fcntl_impl(filc_thread* my_thread, int fd, int cmd, filc_cc_cursor* args)
{
    check_fd(fd);
    static const bool verbose = false;
    
    bool have_arg_int = false;
    bool have_arg_flock = false;
    bool have_arg_uint64_ptr = false;
    bool have_arg_f_owner_ex = false;
    bool have_arg_uids = false;
    filc_access_kind ptr_access_kind = filc_read_access;
    switch (cmd) {
    case F_DUPFD:
    case F_DUPFD_CLOEXEC:
    case F_SETFD:
    case F_SETFL:
    case F_SETOWN:
    case F_ADD_SEALS:
    case F_SETLEASE:
    case F_NOTIFY:
    case F_SETPIPE_SZ:
    case F_SETSIG:
        have_arg_int = true;
        break;
    case F_GETLK:
    case F_OFD_GETLK:
        have_arg_flock = true;
        ptr_access_kind = filc_write_access;
        break;
    case F_SETLK:
    case F_SETLKW:
    case F_OFD_SETLK:
    case F_OFD_SETLKW:
    case F_CANCELLK:
        have_arg_flock = true;
        break;
    case F_GET_RW_HINT:
    case F_GET_FILE_RW_HINT:
        have_arg_uint64_ptr = true;
        ptr_access_kind = filc_write_access;
        break;
    case F_SET_RW_HINT:
    case F_SET_FILE_RW_HINT:
        have_arg_uint64_ptr = true;
        break;
    case F_SETOWN_EX:
        have_arg_f_owner_ex = true;
        break;
    case F_GETOWN_EX:
        have_arg_f_owner_ex = true;
        ptr_access_kind = filc_write_access;
        break;
    case F_GETOWNER_UIDS:
        have_arg_uids = true;
        ptr_access_kind = filc_write_access;
        break;
    case F_GETFD:
    case F_GETFL:
    case F_GETOWN:
    case F_GET_SEALS:
    case F_GETLEASE:
    case F_GETPIPE_SZ:
    case F_GETSIG:
        break;
    default:
        if (verbose)
            pas_log("no cmd!\n");
        filc_set_errno(EINVAL);
        return -1;
    }
    int arg_int = 0;
    void* arg_ptr = NULL;
    if (have_arg_int)
        arg_int = filc_cc_cursor_get_next_int(my_thread, args);
    else if (have_arg_flock) {
        filc_ptr flock_ptr = filc_cc_cursor_get_next_ptr(my_thread, args);
        filc_check_access(flock_ptr, sizeof(struct flock), ptr_access_kind);
        arg_ptr = filc_ptr_ptr(flock_ptr);
    } else if (have_arg_uint64_ptr) {
        filc_ptr uint64_ptr = filc_cc_cursor_get_next_ptr(my_thread, args);
        filc_check_access(uint64_ptr, sizeof(uint64_t), ptr_access_kind);
        arg_ptr = filc_ptr_ptr(uint64_ptr);
    } else if (have_arg_f_owner_ex) {
        filc_ptr f_owner_ex_ptr = filc_cc_cursor_get_next_ptr(my_thread, args);
        filc_check_access(f_owner_ex_ptr, sizeof(struct f_owner_ex), ptr_access_kind);
        arg_ptr = filc_ptr_ptr(f_owner_ex_ptr);
    } else if (have_arg_uids) {
        filc_ptr uids_ptr = filc_cc_cursor_get_next_ptr(my_thread, args);
        filc_check_access(uids_ptr, sizeof(uid_t) * 2, ptr_access_kind);
        arg_ptr = filc_ptr_ptr(uids_ptr);
    }
    if (verbose)
        pas_log("so far so good.\n");
    int result;
    filc_exit(my_thread);
    if (have_arg_int)
        result = fcntl(fd, cmd, arg_int);
    else if (arg_ptr)
        result = fcntl(fd, cmd, arg_ptr);
    else
        result = fcntl(fd, cmd);
    int my_errno = errno;
    filc_enter(my_thread);
    if (verbose)
        pas_log("result = %d\n", result);
    if (result == -1) {
        if (verbose)
            pas_log("error = %s\n", strerror(my_errno));
        filc_set_errno(my_errno);
    }
    return result;
}

int filc_native_zsys_poll(filc_thread* my_thread, filc_ptr pollfds_ptr, unsigned long nfds,
                          int timeout)
{
    filc_check_write(pollfds_ptr, filc_mul_size(sizeof(struct pollfd), nfds));
    struct pollfd* pollfds = (struct pollfd*)filc_ptr_ptr(pollfds_ptr);
    filc_exit(my_thread);
    int result = poll(pollfds, nfds, timeout);
    int my_errno = errno;
    filc_enter(my_thread);
    if (result < 0)
        filc_set_errno(my_errno);
    return result;
}

int filc_native_zsys_acct(filc_thread* my_thread, filc_ptr file_ptr)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(file_ptr);
    filc_internal_panic(NULL, "acct not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    char* file = filc_check_and_get_tmp_str(my_thread, file_ptr);
    filc_exit(my_thread);
    int result = acct(file);
    int my_errno = errno;
    filc_enter(my_thread);
    PAS_ASSERT(!result || result == -1);
    if (result < 0)
        filc_set_errno(my_errno);
    return result;
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_setgroups(filc_thread* my_thread, size_t size, filc_ptr list_ptr)
{
    static const bool verbose = false;
    
    size_t total_size;
    FILC_CHECK(
        !pas_mul_uintptr_overflow(sizeof(unsigned), size, &total_size),
        NULL,
        "size argument too big, causes overflow; size = %zu.",
        size);
    filc_check_read(list_ptr, total_size);
    filc_exit(my_thread);
    PAS_ASSERT(sizeof(gid_t) == sizeof(unsigned));
    if (verbose) {
        pas_log("size = %zu\n", size);
        pas_log("NGROUPS_MAX = %zu\n", (size_t)NGROUPS_MAX);
    }
    int result = setgroups(size, (gid_t*)filc_ptr_ptr(list_ptr));
    int my_errno = errno;
    filc_enter(my_thread);
    if (verbose)
        pas_log("result = %d, error = %s\n", result, strerror(my_errno));
    if (result < 0)
        filc_set_errno(my_errno);
    return result;
}

static bool is_semantically_transparent_madvise_advice(int advice)
{
    switch (advice) {
    case MADV_NORMAL:
    case MADV_RANDOM:
    case MADV_SEQUENTIAL:
    case MADV_WILLNEED:
    case MADV_MERGEABLE:
    case MADV_UNMERGEABLE:
#ifdef MADV_SOFT_OFFLINE
    case MADV_SOFT_OFFLINE:
#endif
    case MADV_HUGEPAGE:
    case MADV_NOHUGEPAGE:
#ifdef MADV_COLLAPSE
    case MADV_COLLAPSE:
#endif
    case MADV_DONTDUMP:
    case MADV_DODUMP:
    case MADV_COLD:
    case MADV_PAGEOUT:
        return true;
    default:
        return false;
    }
}

static void check_madvise_advice(int advice)
{
    switch (advice) {
    case MADV_NORMAL:
    case MADV_RANDOM:
    case MADV_SEQUENTIAL:
    case MADV_WILLNEED:
    case MADV_DONTNEED:
    case MADV_REMOVE:
    case MADV_DOFORK:
    case MADV_MERGEABLE:
    case MADV_UNMERGEABLE:
#ifdef MADV_SOFT_OFFLINE
    case MADV_SOFT_OFFLINE:
#endif
    case MADV_HUGEPAGE:
    case MADV_NOHUGEPAGE:
#ifdef MADV_COLLAPSE
    case MADV_COLLAPSE:
#endif
    case MADV_DONTDUMP:
    case MADV_DODUMP:
    case MADV_WIPEONFORK:
    case MADV_COLD:
    case MADV_PAGEOUT:
#ifdef MADV_POPULATE_READ
    case MADV_POPULATE_READ:
#endif
#ifdef MADV_POPULATE_WRITE
    case MADV_POPULATE_WRITE:
#endif
    case MADV_FREE:
        return;

    case MADV_DONTFORK:
        filc_safety_panic(NULL, "attempted to use MADV_DONTFORK.");

    case MADV_HWPOISON:
        filc_safety_panic(NULL, "attempted to use MADV_HWPOISON.");

#ifdef MADV_GUARD_INSTALL
    case MADV_GUARD_INSTALL:
        /* I'm not sure this thing is safe. Maybe it is tho. */
        filc_safety_panic(NULL, "attempted to use MADV_GUARD_INSTALL.");
#endif

#ifdef MADV_GUARD_REMOVE
    case MADV_GUARD_REMOVE:
        /* I'm not sure this thing is safe. Maybe it is tho. */
        filc_safety_panic(NULL, "attempted to use MADV_GUARD_REMOVE.");
#endif

    default:
        filc_safety_panic(NULL, "attempting to use unrecognized madvise advice %d.", advice);
    }
}

int filc_native_zsys_madvise(filc_thread* my_thread, filc_ptr ptr, size_t length, int advice)
{
    if (!is_semantically_transparent_madvise_advice(advice)) {
        filc_check_write(ptr, length);
        check_mmap(ptr);
        check_madvise_advice(advice);
    }
    return FILC_SYSCALL(my_thread, madvise(filc_ptr_ptr(ptr), length, advice));
}

int filc_native_zsys_mincore(filc_thread* my_thread, filc_ptr addr, size_t len, filc_ptr vec_ptr)
{
    filc_check_write(
        vec_ptr,
        pas_round_up_to_power_of_2(
            len, pas_real_page_size()) / pas_real_page_size());
    filc_exit(my_thread);
    int result = mincore(filc_ptr_ptr(addr), len, (unsigned char*)filc_ptr_ptr(vec_ptr));
    int my_errno = errno;
    filc_enter(my_thread);
    PAS_ASSERT(!result || result == -1);
    if (result < 0)
        filc_set_errno(my_errno);
    return result;
}

int filc_native_zsys_getpriority(filc_thread* my_thread, int which, int who)
{
    filc_exit(my_thread);
    errno = 0;
    int result = getpriority(which, who);
    int my_errno = errno;
    filc_enter(my_thread);
    if (my_errno)
        filc_set_errno(my_errno);
    return result;
}

int filc_native_zsys_setpriority(filc_thread* my_thread, int which, int who, int prio)
{
    filc_exit(my_thread);
    int result = setpriority(which, who, prio);
    int my_errno = errno;
    filc_enter(my_thread);
    PAS_ASSERT(!result || result == -1);
    if (result < 0)
        filc_set_errno(my_errno);
    return result;
}

int filc_native_zsys_gettimeofday(filc_thread* my_thread, filc_ptr tp_ptr, filc_ptr tzp_ptr)
{
    if (filc_ptr_ptr(tp_ptr))
        filc_check_write(tp_ptr, sizeof(struct timeval));
    if (filc_ptr_ptr(tzp_ptr))
        filc_check_write(tzp_ptr, sizeof(struct timezone));
    filc_exit(my_thread);
    int result = gettimeofday((struct timeval*)filc_ptr_ptr(tp_ptr),
                              (struct timezone*)filc_ptr_ptr(tzp_ptr));
    int my_errno = errno;
    filc_enter(my_thread);
    PAS_ASSERT(!result || result == -1);
    if (result < 0)
        filc_set_errno(my_errno);
    return result;
}

int filc_native_zsys_settimeofday(filc_thread* my_thread, filc_ptr tp_ptr, filc_ptr tzp_ptr)
{
    if (filc_ptr_ptr(tp_ptr))
        filc_check_read(tp_ptr, sizeof(struct timeval));
    if (filc_ptr_ptr(tzp_ptr))
        filc_check_read(tzp_ptr, sizeof(struct timezone));
    filc_exit(my_thread);
    int result = settimeofday((const struct timeval*)filc_ptr_ptr(tp_ptr),
                              (const struct timezone*)filc_ptr_ptr(tzp_ptr));
    int my_errno = errno;
    filc_enter(my_thread);
    PAS_ASSERT(!result || result == -1);
    if (result < 0)
        filc_set_errno(my_errno);
    return result;
}

int filc_native_zsys_getrusage(filc_thread* my_thread, int who, filc_ptr rusage_ptr)
{
    filc_check_write(rusage_ptr, sizeof(struct rusage));
    filc_exit(my_thread);
    int result = getrusage(who, (struct rusage*)filc_ptr_ptr(rusage_ptr));
    int my_errno = errno;
    filc_enter(my_thread);
    PAS_ASSERT(!result || result == -1);
    if (result < 0)
        filc_set_errno(my_errno);
    return result;
}

int filc_native_zsys_flock(filc_thread* my_thread, int fd, int operation)
{
    check_fd(fd);
    filc_exit(my_thread);
    int result = flock(fd, operation);
    int my_errno = errno;
    filc_enter(my_thread);
    PAS_ASSERT(!result || result == -1);
    if (result < 0)
        filc_set_errno(my_errno);
    return result;
}

long filc_native_zsys_times(filc_thread* my_thread, filc_ptr times_ptr)
{
    if (filc_ptr_ptr(times_ptr))
        filc_check_write(times_ptr, sizeof(struct tms));
    return FILC_SYSCALL(my_thread, times((struct tms*)filc_ptr_ptr(times_ptr)));
}

static int utimes_impl(filc_thread* my_thread, filc_ptr path_ptr, filc_ptr times_ptr,
                       int (*actual_utimes)(const char*, const struct timeval*))
{
    char* path = filc_check_and_get_tmp_str(my_thread, path_ptr);
    if (filc_ptr_ptr(times_ptr))
        filc_check_read(times_ptr, sizeof(struct timeval) * 2);
    filc_exit(my_thread);
    int result = actual_utimes(path, (const struct timeval*)filc_ptr_ptr(times_ptr));
    int my_errno = errno;
    filc_enter(my_thread);
    PAS_ASSERT(!result || result == -1);
    if (result < 0)
        filc_set_errno(my_errno);
    return result;
}

int filc_native_zsys_utimes(filc_thread* my_thread, filc_ptr path_ptr, filc_ptr times_ptr)
{
    return utimes_impl(my_thread, path_ptr, times_ptr, utimes);
}

int filc_native_zsys_lutimes(filc_thread* my_thread, filc_ptr path_ptr, filc_ptr times_ptr)
{
    return utimes_impl(my_thread, path_ptr, times_ptr, lutimes);
}

int filc_native_zsys_adjtime(filc_thread* my_thread, filc_ptr delta_ptr, filc_ptr olddelta_ptr)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(delta_ptr);
    PAS_UNUSED_PARAM(olddelta_ptr);
    filc_internal_panic(NULL, "adjtime not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    if (filc_ptr_ptr(delta_ptr))
        filc_check_read(delta_ptr, sizeof(struct timeval));
    if (filc_ptr_ptr(olddelta_ptr))
        filc_check_write(olddelta_ptr, sizeof(struct timeval));
    filc_exit(my_thread);
    int result = adjtime((const struct timeval*)filc_ptr_ptr(delta_ptr),
                         (struct timeval*)filc_ptr_ptr(olddelta_ptr));
    int my_errno = errno;
    filc_enter(my_thread);
    PAS_ASSERT(!result || result == -1);
    if (result < 0)
        filc_set_errno(my_errno);
    return result;
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

long filc_native_zsys_pathconf(filc_thread* my_thread, filc_ptr path_ptr, int name)
{
    char* path = filc_check_and_get_tmp_str(my_thread, path_ptr);
    return FILC_SYSCALL(my_thread, pathconf(path, name));
}

long filc_native_zsys_fpathconf(filc_thread* my_thread, int fd, int name)
{
    check_fd(fd);
    return FILC_SYSCALL(my_thread, fpathconf(fd, name));
}

int filc_native_zsys_setrlimit(filc_thread* my_thread, int resource, filc_ptr rlp_ptr)
{
    /* Clients expect that this is the 64-bit setrlimit. */
    PAS_ASSERT(sizeof(rlim_t) == 8);
    filc_check_read(rlp_ptr, sizeof(struct rlimit));
    return FILC_SYSCALL(my_thread, setrlimit(resource, (struct rlimit*)filc_ptr_ptr(rlp_ptr)));
}

/* It's totally a goal to implement SysV IPC, including the shared memory parts. I just don't have to,
   yet. */
int filc_native_zsys_semget(filc_thread* my_thread, int key, int nsems, int flag)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(key);
    PAS_UNUSED_PARAM(nsems);
    PAS_UNUSED_PARAM(flag);
    filc_internal_panic(NULL, "semget not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    return FILC_SYSCALL(my_thread, semget(key, nsems, flag));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_semctl(filc_thread* my_thread, int semid, int semnum, int cmd,
                            filc_cc_cursor* args)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(semid);
    PAS_UNUSED_PARAM(semnum);
    PAS_UNUSED_PARAM(cmd);
    PAS_UNUSED_PARAM(args);
    filc_internal_panic(NULL, "semctl not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    switch (cmd) {
    case IPC_STAT:
    case IPC_SET:
    case SEM_STAT: {
        filc_ptr semid_ds_ptr = filc_cc_cursor_get_next_ptr(my_thread, args);
        filc_check_write(semid_ds_ptr, sizeof(struct semid_ds));
        return FILC_SYSCALL(
            my_thread, semctl(semid, semnum, cmd, (struct semid_ds*)filc_ptr_ptr(semid_ds_ptr)));
    }

    case IPC_RMID:
    case GETNCNT:
    case GETPID:
    case GETVAL:
    case GETZCNT:
        return FILC_SYSCALL(my_thread, semctl(semid, semnum, cmd));

    case IPC_INFO:
    case SEM_INFO:
    case SEM_STAT_ANY: {
        filc_ptr seminfo_ptr = filc_cc_cursor_get_next_ptr(my_thread, args);
        filc_check_write(seminfo_ptr, sizeof(struct seminfo));
        return FILC_SYSCALL(
            my_thread, semctl(semid, semnum, cmd, (struct seminfo*)filc_ptr_ptr(seminfo_ptr)));
    }

    case GETALL:
    case SETALL: {
        filc_ptr array_ptr = filc_cc_cursor_get_next_ptr(my_thread, args);
        struct semid_ds stat_buf;
        if (FILC_SYSCALL(my_thread, semctl(semid, 0, IPC_STAT, &stat_buf)) < 0)
            return -1;
        size_t byte_size = filc_mul_size((size_t)stat_buf.sem_nsems, sizeof(unsigned short));
        if (cmd == GETALL)
            filc_check_write(array_ptr, byte_size);
        else
            filc_check_read(array_ptr, byte_size);
        return FILC_SYSCALL(
            my_thread, semctl(semid, semnum, cmd, (unsigned short*)filc_ptr_ptr(array_ptr)));
    }

    case SETVAL: {
        int val = filc_cc_cursor_get_next_int(my_thread, args);
        return FILC_SYSCALL(my_thread, semctl(semid, semnum, cmd, val));
    }

    default:
        filc_set_errno(EINVAL);
        return -1;
    }
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_semop(filc_thread* my_thread, int semid, filc_ptr array_ptr, size_t nops)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(semid);
    PAS_UNUSED_PARAM(array_ptr);
    PAS_UNUSED_PARAM(nops);
    filc_internal_panic(NULL, "semop not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    filc_check_write(array_ptr, filc_mul_size(nops, sizeof(struct sembuf)));
    return FILC_SYSCALL(my_thread, semop(semid, (struct sembuf*)filc_ptr_ptr(array_ptr), nops));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_semtimedop(filc_thread* my_thread, int semid, filc_ptr array_ptr, size_t nops,
                                filc_ptr ts_ptr)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(semid);
    PAS_UNUSED_PARAM(array_ptr);
    PAS_UNUSED_PARAM(nops);
    PAS_UNUSED_PARAM(ts_ptr);
    filc_internal_panic(NULL, "semtimedop not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    if (filc_ptr_ptr(ts_ptr))
        filc_check_read(ts_ptr, sizeof(struct timespec));
    filc_check_write(array_ptr, filc_mul_size(nops, sizeof(struct sembuf)));
    return FILC_SYSCALL(
        my_thread, semtimedop(semid, (struct sembuf*)filc_ptr_ptr(array_ptr), nops,
                              (const struct timespec*)filc_ptr_ptr(ts_ptr)));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_shmget(filc_thread* my_thread, int key, size_t size, int flag)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(key);
    PAS_UNUSED_PARAM(size);
    PAS_UNUSED_PARAM(flag);
    filc_internal_panic(NULL, "shmget not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    return FILC_SYSCALL(my_thread, shmget(key, size, flag));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_shmctl(filc_thread* my_thread, int shmid, int cmd, filc_ptr buf_ptr)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(shmid);
    PAS_UNUSED_PARAM(cmd);
    PAS_UNUSED_PARAM(buf_ptr);
    filc_internal_panic(NULL, "shmctl not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    if (filc_ptr_ptr(buf_ptr))
        filc_check_write(buf_ptr, sizeof(struct shmid_ds));
    return FILC_SYSCALL(my_thread, shmctl(shmid, cmd, (struct shmid_ds*)filc_ptr_ptr(buf_ptr)));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

filc_ptr filc_native_zsys_shmat(filc_thread* my_thread, int shmid, filc_ptr addr_ptr, int flag)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(shmid);
    PAS_UNUSED_PARAM(addr_ptr);
    PAS_UNUSED_PARAM(flag);
    filc_internal_panic(NULL, "shmat not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    size_t length;
    filc_ptr result = mmap_error_result();

    if (filc_ptr_ptr(addr_ptr)) {
        filc_set_errno(EINVAL);
        return mmap_error_result();
    }

    /* We need to know the size of the shared memory before we attach it for real. We can ask for the
       size using semctl, but the trouble with that is that any other process could delete the shmid
       and presumably cause it to get reused (with a different size) in between when we ask for the
       size and when we rely on the size.
       
       So, we "lock" the shmid by doing a dummy shmat, and then shmdt'ing the dummy.
       
       Gross! */
    void* dummy = FILC_SYSCALL(my_thread, shmat(shmid, NULL, SHM_RDONLY));
    PAS_ASSERT(dummy);
    if (dummy == (void*)(intptr_t)-1)
        return mmap_error_result();

    void* raw_result;
    struct shmid_ds stat;
    if (FILC_SYSCALL(my_thread, shmctl(shmid, IPC_STAT, &stat)) < 0)
        goto done;
    
    length = pas_round_up_to_power_of_2(stat.shm_segsz, pas_real_page_size());
    
    /* And now we hold the dummy attachment until we make the real attachment, so that the length we
       got from it remains valid. */
    
    addr_ptr = filc_ptr_create_with_object(
        my_thread, allocate_aligned_impl(
            my_thread, length, pas_real_page_size(),
            FILC_OBJECT_FLAG_MMAP, filc_exit_allowed, NULL));

    raw_result = FILC_SYSCALL(
        my_thread, shmat(shmid, filc_ptr_ptr(addr_ptr), flag | SHM_REMAP));

    PAS_ASSERT(raw_result == (void*)(intptr_t)-1 || raw_result == filc_ptr_ptr(addr_ptr));
    if (raw_result == filc_ptr_ptr(addr_ptr)) {
        filc_check_write(addr_ptr, length); /* Make sure someone didn't munmap concurrently. */
        result = addr_ptr;
    }
    
done:
    filc_exit(my_thread);
    shmdt(dummy);
    filc_enter(my_thread);
    return result;
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_shmdt(filc_thread* my_thread, filc_ptr addr_ptr)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(addr_ptr);
    filc_internal_panic(NULL, "shmdt not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    FILC_CHECK(
        filc_ptr_ptr(addr_ptr) == filc_ptr_lower(addr_ptr),
        NULL,
        "attempt to shmdt a pointer not to the base of the capability (ptr = %s).",
        filc_ptr_to_new_string(addr_ptr));
    size_t available = filc_ptr_available(addr_ptr);
    FILC_CHECK(
        available,
        NULL,
        "attempt to shmdt a pointer with zero bytes available (ptr = %s).",
        filc_ptr_to_new_string(addr_ptr));
    filc_check_write(addr_ptr, available);
    check_mmap(addr_ptr);
    PAS_ASSERT(pas_is_aligned(available, pas_real_page_size()));
    filc_free(filc_ptr_object(addr_ptr));
    filc_exit(my_thread);
    filc_unmap(filc_ptr_ptr(addr_ptr), available);
    filc_enter(my_thread);
    return 0;
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_msgget(filc_thread* my_thread, int key, int msgflg)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(key);
    PAS_UNUSED_PARAM(msgflg);
    filc_internal_panic(NULL, "msgget not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    return FILC_SYSCALL(my_thread, msgget(key, msgflg));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_msgctl(filc_thread* my_thread, int msgid, int cmd, filc_ptr buf_ptr)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(msgid);
    PAS_UNUSED_PARAM(cmd);
    PAS_UNUSED_PARAM(buf_ptr);
    filc_internal_panic(NULL, "msgctl not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    if (filc_ptr_ptr(buf_ptr))
        filc_check_write(buf_ptr, sizeof(struct msqid_ds));
    return FILC_SYSCALL(my_thread, msgctl(msgid, cmd, (struct msqid_ds*)filc_ptr_ptr(buf_ptr)));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

long filc_native_zsys_msgrcv(filc_thread* my_thread, int msgid, filc_ptr msgp_ptr, size_t msgsz,
                             long msgtyp, int msgflg)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(msgid);
    PAS_UNUSED_PARAM(msgp_ptr);
    PAS_UNUSED_PARAM(msgsz);
    PAS_UNUSED_PARAM(msgtyp);
    PAS_UNUSED_PARAM(msgflg);
    filc_internal_panic(NULL, "msgrcv not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    filc_check_write(msgp_ptr, filc_add_size(PAS_OFFSETOF(struct msgbuf, mtext), msgsz));
    return FILC_SYSCALL(my_thread, msgrcv(msgid, filc_ptr_ptr(msgp_ptr), msgsz, msgtyp, msgflg));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_msgsnd(filc_thread* my_thread, int msgid, filc_ptr msgp_ptr, size_t msgsz,
                            int msgflg)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(msgid);
    PAS_UNUSED_PARAM(msgp_ptr);
    PAS_UNUSED_PARAM(msgsz);
    PAS_UNUSED_PARAM(msgflg);
    filc_internal_panic(NULL, "msgsnd not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    filc_check_read(msgp_ptr, filc_add_size(PAS_OFFSETOF(struct msgbuf, mtext), msgsz));
    return FILC_SYSCALL(my_thread, msgsnd(msgid, filc_ptr_ptr(msgp_ptr), msgsz, msgflg));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_futimes(filc_thread* my_thread, int fd, filc_ptr times_ptr)
{
    check_fd(fd);
    if (filc_ptr_ptr(times_ptr))
        filc_check_read(times_ptr, sizeof(struct timeval) * 2);
    return FILC_SYSCALL(my_thread, futimes(fd, (const struct timeval*)filc_ptr_ptr(times_ptr)));
}

int filc_native_zsys_futimesat(filc_thread* my_thread, int fd, filc_ptr path_ptr, filc_ptr times_ptr)
{
    check_fd(fd);
    if (filc_ptr_ptr(times_ptr))
        filc_check_read(times_ptr, sizeof(struct timeval) * 2);
    char* path = filc_check_and_get_tmp_str(my_thread, path_ptr);
    return FILC_SYSCALL(my_thread, futimesat(fd, path,
                                             (const struct timeval*)filc_ptr_ptr(times_ptr)));
}

int filc_native_zsys_clock_settime(filc_thread* my_thread, int clock_id, filc_ptr tp_ptr)
{
    filc_check_read(tp_ptr, sizeof(struct timespec));
    filc_exit(my_thread);
    int result = clock_settime(clock_id, (struct timespec*)filc_ptr_ptr(tp_ptr));
    int my_errno = errno;
    filc_enter(my_thread);
    PAS_ASSERT(!result || result == -1);
    if (result < 0)
        filc_set_errno(my_errno);
    return result;
}

int filc_native_zsys_clock_getres(filc_thread* my_thread, int clock_id, filc_ptr tp_ptr)
{
    filc_check_write(tp_ptr, sizeof(struct timespec));
    filc_exit(my_thread);
    int result = clock_getres(clock_id, (struct timespec*)filc_ptr_ptr(tp_ptr));
    int my_errno = errno;
    filc_enter(my_thread);
    PAS_ASSERT(!result || result == -1);
    if (result < 0)
        filc_set_errno(my_errno);
    return result;
}

int filc_native_zsys_getresgid(filc_thread* my_thread, filc_ptr rgid_ptr, filc_ptr egid_ptr,
                               filc_ptr sgid_ptr)
{
    filc_check_write(rgid_ptr, sizeof(gid_t));
    filc_check_write(egid_ptr, sizeof(gid_t));
    filc_check_write(sgid_ptr, sizeof(gid_t));
    return FILC_SYSCALL(my_thread, getresgid((gid_t*)filc_ptr_ptr(rgid_ptr),
                                             (gid_t*)filc_ptr_ptr(egid_ptr),
                                             (gid_t*)filc_ptr_ptr(sgid_ptr)));
}

int filc_native_zsys_getresuid(filc_thread* my_thread, filc_ptr ruid_ptr, filc_ptr euid_ptr,
                               filc_ptr suid_ptr)
{
    filc_check_write(ruid_ptr, sizeof(uid_t));
    filc_check_write(euid_ptr, sizeof(uid_t));
    filc_check_write(suid_ptr, sizeof(uid_t));
    return FILC_SYSCALL(my_thread, getresuid((uid_t*)filc_ptr_ptr(ruid_ptr),
                                             (uid_t*)filc_ptr_ptr(euid_ptr),
                                             (uid_t*)filc_ptr_ptr(suid_ptr)));
}

int filc_native_zsys_setresgid(filc_thread* my_thread, unsigned rgid, unsigned egid, unsigned sgid)
{
    return FILC_SYSCALL(my_thread, setresgid(rgid, egid, sgid));
}

int filc_native_zsys_setresuid(filc_thread* my_thread, unsigned ruid, unsigned euid, unsigned suid)
{
    return FILC_SYSCALL(my_thread, setresuid(ruid, euid, suid));
}

int filc_native_zsys_sched_setparam(filc_thread* my_thread, int pid, filc_ptr param_buf)
{
    filc_check_read(param_buf, sizeof(struct sched_param));
    return FILC_SYSCALL(
        my_thread, sched_setparam(pid, (const struct sched_param*)filc_ptr_ptr(param_buf)));
}

int filc_native_zsys_sched_getparam(filc_thread* my_thread, int pid, filc_ptr param_buf)
{
    filc_check_write(param_buf, sizeof(struct sched_param));
#if PAS_COSMO
    return FILC_SYSCALL(my_thread,
                        sched_getparam(pid, (struct sched_param*)filc_ptr_ptr(param_buf)));
#else /* PAS_COSMO -> so !PAS_COSMO */
    return FILC_SYSCALL(my_thread, syscall(SYS_sched_getparam, pid,
                                           (struct sched_param*)filc_ptr_ptr(param_buf)));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_sched_setscheduler(filc_thread* my_thread, int pid, int policy,
                                        filc_ptr param_buf)
{
    filc_check_read(param_buf, sizeof(struct sched_param));
    return FILC_SYSCALL(
        my_thread, sched_setscheduler(pid, policy,
                                      (const struct sched_param*)filc_ptr_ptr(param_buf)));
}

int filc_native_zsys_sched_getscheduler(filc_thread* my_thread, int pid)
{
#if PAS_COSMO
    return FILC_SYSCALL(my_thread, sched_getscheduler(pid));
#else /* PAS_COSMO -> so !PAS_COSMO */
    return FILC_SYSCALL(my_thread, syscall(SYS_sched_getscheduler, pid));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_sched_get_priority_min(filc_thread* my_thread, int policy)
{
    return FILC_SYSCALL(my_thread, sched_get_priority_min(policy));
}

int filc_native_zsys_sched_get_priority_max(filc_thread* my_thread, int policy)
{
    return FILC_SYSCALL(my_thread, sched_get_priority_max(policy));
}

int filc_native_zsys_sched_rr_get_interval(filc_thread* my_thread, int pid, filc_ptr interval_ptr)
{
    filc_check_write(interval_ptr, sizeof(struct timespec));
    return FILC_SYSCALL(
        my_thread, sched_rr_get_interval(pid, (struct timespec*)filc_ptr_ptr(interval_ptr)));
}

int filc_native_zsys_eaccess(filc_thread* my_thread, filc_ptr path_ptr, int mode)
{
    char* path = filc_check_and_get_tmp_str(my_thread, path_ptr);
    return FILC_SYSCALL(my_thread, eaccess(path, mode));
}

int filc_native_zsys_fexecve(filc_thread* my_thread, int fd, filc_ptr argv_ptr, filc_ptr envp_ptr)
{
    check_fd(fd);
    char** argv = filc_check_and_get_null_terminated_string_array(my_thread, argv_ptr);
    char** envp = filc_check_and_get_null_terminated_string_array(my_thread, envp_ptr);
    return FILC_SYSCALL(my_thread, fexecve(fd, argv, envp));
}

int filc_native_zsys_isatty(filc_thread* my_thread, int fd)
{
    check_fd(fd);
    filc_exit(my_thread);
    errno = 0;
    int result = isatty(fd);
    int my_errno = errno;
    filc_enter(my_thread);
    if (!result && my_errno)
        filc_set_errno(my_errno);
    return result;
}

int filc_native_zsys_uname(filc_thread* my_thread, filc_ptr buf_ptr)
{
    filc_check_write(buf_ptr, sizeof(struct utsname));
    return FILC_SYSCALL(my_thread, uname((struct utsname*)filc_ptr_ptr(buf_ptr)));
}

int filc_native_zsys_sendfile(filc_thread* my_thread, int out_fd, int in_fd, filc_ptr offset_ptr,
                              size_t count)
{
    check_fd(out_fd);
    check_fd(in_fd);
    if (filc_ptr_ptr(offset_ptr)) {
        PAS_ASSERT(sizeof(long) == sizeof(off_t));
        filc_check_write(offset_ptr, sizeof(off_t));
    }
    return FILC_SYSCALL(my_thread, sendfile(out_fd, in_fd, (off_t*)filc_ptr_ptr(offset_ptr), count));
}

void filc_native_zsys_futex_wake(filc_thread* my_thread, filc_ptr addr_ptr, int cnt, int priv)
{
    static const bool verbose = false;
    if (verbose)
        pas_log("[%d] futex_wake on %p, priv = %d\n", pas_getpid(), filc_ptr_ptr(addr_ptr), priv);
    filc_exit(my_thread);
    yolo_futex_wake((volatile int*)filc_ptr_ptr(addr_ptr), cnt, priv);
    filc_enter(my_thread);
}

void filc_native_zsys_futex_wait(filc_thread* my_thread, filc_ptr addr_ptr, int val, int priv)
{
    filc_check_read(addr_ptr, sizeof(int));
    filc_exit(my_thread);
    yolo_futex_wait((volatile int*)filc_ptr_ptr(addr_ptr), val, priv);
    filc_enter(my_thread);
}

int filc_native_zsys_futex_timedwait(filc_thread* my_thread, filc_ptr addr_ptr, int val, int clock_id,
                                     filc_ptr timeout_ptr, int priv)
{
    static const bool verbose = false;
    if (verbose)
        pas_log("[%d] futex_timedwait on %p, priv = %d\n", pas_getpid(), filc_ptr_ptr(addr_ptr), priv);
    filc_check_read(addr_ptr, sizeof(int));
    if (filc_ptr_ptr(timeout_ptr))
        filc_check_read(timeout_ptr, sizeof(struct timespec));
    filc_exit(my_thread);
    int result = yolo_futex_timedwait((volatile int*)filc_ptr_ptr(addr_ptr), val, clock_id,
                                      (const struct timespec*)filc_ptr_ptr(timeout_ptr), priv);
    filc_enter(my_thread);
    if (verbose)
        pas_log("[%d] returned: futex_timedwait on %p, priv = %d\n", pas_getpid(), filc_ptr_ptr(addr_ptr), priv);
    return result;
}

int filc_native_zsys_futex_unlock_pi(filc_thread* my_thread, filc_ptr addr_ptr, int priv)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(addr_ptr);
    PAS_UNUSED_PARAM(priv);
    filc_internal_panic(NULL, "futex_unlock_pi not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    filc_check_write(addr_ptr, sizeof(int));
    filc_exit(my_thread);
    int result = yolo_futex_unlock_pi((volatile int*)filc_ptr_ptr(addr_ptr), priv);
    filc_enter(my_thread);
    return result;
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_futex_lock_pi(filc_thread* my_thread, filc_ptr addr_ptr, int priv,
                                   filc_ptr timeout_ptr)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(addr_ptr);
    PAS_UNUSED_PARAM(priv);
    PAS_UNUSED_PARAM(timeout_ptr);
    filc_internal_panic(NULL, "futex_lock_pi not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    filc_check_write(addr_ptr, sizeof(int));
    if (filc_ptr_ptr(timeout_ptr))
        filc_check_read(timeout_ptr, sizeof(struct timespec));
    filc_exit(my_thread);
    int result = yolo_futex_lock_pi((volatile int*)filc_ptr_ptr(addr_ptr), priv,
                                    (const struct timespec*)filc_ptr_ptr(timeout_ptr));
    filc_enter(my_thread);
    return result;
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

void filc_native_zsys_futex_requeue(filc_thread* my_thread, filc_ptr addr_ptr, int priv,
                                    int wake_count, int requeue_count, filc_ptr addr2_ptr)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(addr_ptr);
    PAS_UNUSED_PARAM(priv);
    PAS_UNUSED_PARAM(wake_count);
    PAS_UNUSED_PARAM(requeue_count);
    PAS_UNUSED_PARAM(addr2_ptr);
    filc_internal_panic(NULL, "futex_requeue not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    filc_exit(my_thread);
    yolo_futex_requeue((volatile int*)filc_ptr_ptr(addr_ptr), priv, wake_count, requeue_count,
                       (volatile int*)filc_ptr_ptr(addr2_ptr));
    filc_enter(my_thread);
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_getdents(filc_thread* my_thread, int fd, filc_ptr dirent_ptr, size_t size)
{
    check_fd(fd);
    filc_check_write(dirent_ptr, size);
#if PAS_COSMO
    /* Cosmo doesn't have a public getdents(3), but it does have the raw
       sys_getdents thunk (this is exactly what cosmo's own readdir() calls;
       on Linux it is getdents(2), on aarch64 the kernel's getdents slot holds
       the getdents64-shaped call).  The trailing argument is only used by the
       BSD getdirentries shapes.  This has to work, since the pizlonated
       user-side readdir() runs through this forwarder. */
    long basep = 0;
    return FILC_SYSCALL(my_thread,
                        sys_getdents(fd, (struct dirent*)filc_ptr_ptr(dirent_ptr), size, &basep));
#elif PAS_GLIBC
#if !defined(_LARGEFILE64_SOURCE)
#error "Fil-C runtime requires _LARGEFILE64_SOURCE"
#endif
#define getdents getdents64
    return FILC_SYSCALL(my_thread, getdents(fd, (struct dirent*)filc_ptr_ptr(dirent_ptr), size));
#else /* PAS_COSMO -> so !PAS_COSMO && !PAS_GLIBC */
    return FILC_SYSCALL(my_thread, getdents(fd, (struct dirent*)filc_ptr_ptr(dirent_ptr), size));
#endif /* PAS_COSMO -> so end of !PAS_COSMO && !PAS_GLIBC */
}

long filc_native_zsys_getrandom(filc_thread* my_thread, filc_ptr buf_ptr, size_t buflen,
                                unsigned flags)
{
    filc_check_write(buf_ptr, buflen);
    return FILC_SYSCALL(my_thread, getrandom(filc_ptr_ptr(buf_ptr), buflen, flags));
}

int filc_native_zsys_epoll_create1_impl(filc_thread* my_thread, int flags)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(flags);
    filc_internal_panic(NULL, "epoll_create1 not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    return FILC_SYSCALL(my_thread, epoll_create1(flags));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

#if !PAS_COSMO
/* Cosmo doesn't expose epoll, so none of the epoll marshalling below is
   needed (or even compiles) there; the epoll forwarders panic under
   PAS_COSMO instead. */
struct user_epoll_event {
	uint32_t events;
	epoll_data_t data;
};

static struct epoll_event* from_user_epoll_event(filc_thread* my_thread, filc_ptr ev_ptr)
{
    if (!filc_ptr_ptr(ev_ptr))
        return NULL;
    struct epoll_event* ev = (struct epoll_event*)filc_bmalloc_allocate_tmp(my_thread, sizeof(struct epoll_event));
    filc_check_read(ev_ptr, sizeof(struct user_epoll_event));
    struct user_epoll_event* user_ev = (struct user_epoll_event*)filc_ptr_ptr(ev_ptr);
    ev->events = user_ev->events;
    memcpy(&ev->data, &user_ev->data, sizeof(epoll_data_t));
    return ev;
}

static struct epoll_event* make_epoll_events(filc_thread* my_thread, int maxevents)
{
    return (struct epoll_event*)filc_bmalloc_allocate_tmp(my_thread, filc_mul_size(maxevents, sizeof(struct epoll_event)));
}

static int to_user_epoll_events(int result, struct epoll_event* evs, filc_ptr evs_ptr)
{
    if (result < 0)
        return result;
    filc_check_write(evs_ptr, filc_mul_size(result, sizeof(struct user_epoll_event)));
    struct user_epoll_event* user_evs = (struct user_epoll_event*)filc_ptr_ptr(evs_ptr);
    int index;
    for (index = result; index--;) {
        user_evs[index].events = evs[index].events;
        memcpy(&user_evs[index].data, &evs[index].data, sizeof(epoll_data_t));
    }
    return result;
}
#endif /* !PAS_COSMO */

int filc_native_zsys_epoll_ctl_impl(filc_thread* my_thread, int epfd, int op, int fd,
                                    filc_ptr event_ptr)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(epfd);
    PAS_UNUSED_PARAM(op);
    PAS_UNUSED_PARAM(fd);
    PAS_UNUSED_PARAM(event_ptr);
    filc_internal_panic(NULL, "epoll_ctl not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    check_fd(epfd);
    check_fd(fd);
    struct epoll_event* ev = from_user_epoll_event(my_thread, event_ptr);
    return FILC_SYSCALL(my_thread, epoll_ctl(epfd, op, fd, ev));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_epoll_wait_impl(filc_thread* my_thread, int epfd, filc_ptr events_ptr,
                                     int maxevents, int timeout)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(epfd);
    PAS_UNUSED_PARAM(events_ptr);
    PAS_UNUSED_PARAM(maxevents);
    PAS_UNUSED_PARAM(timeout);
    filc_internal_panic(NULL, "epoll_wait not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    check_fd(epfd);
    struct epoll_event* evs = make_epoll_events(my_thread, maxevents);
    return to_user_epoll_events(
        FILC_SYSCALL(my_thread, epoll_wait(epfd, evs, maxevents, timeout)),
        evs, events_ptr);
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_epoll_pwait_impl(filc_thread* my_thread, int epfd, filc_ptr events_ptr,
                                      int maxevents, int timeout, filc_ptr sigmask_ptr)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(epfd);
    PAS_UNUSED_PARAM(events_ptr);
    PAS_UNUSED_PARAM(maxevents);
    PAS_UNUSED_PARAM(timeout);
    PAS_UNUSED_PARAM(sigmask_ptr);
    filc_internal_panic(NULL, "epoll_pwait not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    check_fd(epfd);
    sigset_t* sigmask = NULL;
    if (filc_ptr_ptr(sigmask_ptr)) {
        filc_check_user_sigset(sigmask_ptr, filc_read_access);
        sigmask = (sigset_t*)filc_bmalloc_allocate_tmp(my_thread, sizeof(sigset_t));
        filc_from_user_sigset((sigset_t*)filc_ptr_ptr(sigmask_ptr), sigmask);
    }
    struct epoll_event* evs = make_epoll_events(my_thread, maxevents);
    return to_user_epoll_events(
        FILC_SYSCALL(my_thread, epoll_pwait(epfd, evs, maxevents, timeout, sigmask)),
        evs, events_ptr);
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_epoll_pwait2_impl(filc_thread* my_thread, int epfd, filc_ptr events_ptr,
                                       int maxevents, filc_ptr timeout_ptr, filc_ptr sigmask_ptr)
{
#if PAS_GLIBC
    check_fd(epfd);
    sigset_t* sigmask = NULL;
    if (filc_ptr_ptr(sigmask_ptr)) {
        filc_check_user_sigset(sigmask_ptr, filc_read_access);
        sigmask = (sigset_t*)filc_bmalloc_allocate_tmp(my_thread, sizeof(sigset_t));
        filc_from_user_sigset((sigset_t*)filc_ptr_ptr(sigmask_ptr), sigmask);
    }
    struct epoll_event* evs = make_epoll_events(my_thread, maxevents);
    if (filc_ptr_ptr(timeout_ptr))
        filc_check_read(timeout_ptr, sizeof(struct timespec));
    return to_user_epoll_events(
        FILC_SYSCALL(
            my_thread,
            epoll_pwait2(
                epfd, evs, maxevents, (const struct timespec*)filc_ptr_ptr(timeout_ptr), sigmask)),
        evs, events_ptr);
#else
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(epfd);
    PAS_UNUSED_PARAM(events_ptr);
    PAS_UNUSED_PARAM(maxevents);
    PAS_UNUSED_PARAM(timeout_ptr);
    PAS_UNUSED_PARAM(sigmask_ptr);
    filc_internal_panic(NULL, "epoll_pwait2 not supported.");
#endif
}

int filc_native_zsys_sysinfo(filc_thread* my_thread, filc_ptr info_ptr)
{
    filc_check_write(info_ptr, sizeof(struct sysinfo));
    return FILC_SYSCALL(my_thread, sysinfo((struct sysinfo*)filc_ptr_ptr(info_ptr)));
}

int filc_native_zsys_sched_setaffinity(filc_thread* my_thread, int tid, size_t size, filc_ptr set_ptr)
{
    filc_check_read(set_ptr, size);
    return FILC_SYSCALL(
        my_thread, sched_setaffinity(tid, size, (const cpu_set_t*)filc_ptr_ptr(set_ptr)));
}

int filc_native_zsys_raw_sched_getaffinity(filc_thread* my_thread, int tid, size_t size, filc_ptr set_ptr)
{
    filc_check_write(set_ptr, size);
#if PAS_COSMO
    /* Cosmo doesn't let us do a raw sched_getaffinity syscall, but it does
       expose the same thing as sched_getaffinity(3), which is what the yolo
       syscall() shim would have to call anyway. */
    return FILC_SYSCALL(my_thread,
                        sched_getaffinity(tid, size, (cpu_set_t*)filc_ptr_ptr(set_ptr)));
#else /* PAS_COSMO -> so !PAS_COSMO */
    return FILC_SYSCALL(my_thread,
                        syscall(SYS_sched_getaffinity, tid, size,
                                (unsigned long *)filc_ptr_ptr(set_ptr)));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_sched_getaffinity(filc_thread* my_thread, int tid, size_t size, filc_ptr set_ptr)
{
    filc_check_write(set_ptr, size);
    return FILC_SYSCALL(my_thread, sched_getaffinity(tid, size, (cpu_set_t*)filc_ptr_ptr(set_ptr)));
}

long filc_native_zsys_get_mempolicy(filc_thread* my_thread, filc_ptr mode, filc_ptr nodemask,
                                    unsigned long maxnode, filc_ptr addr, unsigned long flags)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(mode);
    PAS_UNUSED_PARAM(nodemask);
    PAS_UNUSED_PARAM(maxnode);
    PAS_UNUSED_PARAM(addr);
    PAS_UNUSED_PARAM(flags);
    filc_internal_panic(NULL, "get_mempolicy not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    if (filc_ptr_ptr(mode))
        filc_check_write(mode, sizeof(int));
    if (filc_ptr_ptr(nodemask)) {
        filc_check_write(
            nodemask,
            filc_mul_size(sizeof(unsigned long),
                          filc_add_size(maxnode, 8 * sizeof(unsigned long) - 1) /
                              (8 * sizeof(unsigned long))));
    }
    if (filc_ptr_ptr(addr))
        filc_check_read(addr, 1);
    return FILC_SYSCALL(my_thread,
                        syscall(SYS_get_mempolicy, (int *)filc_ptr_ptr(mode),
                                (unsigned long *)filc_ptr_ptr(nodemask),
                                maxnode, filc_ptr_ptr(addr), flags));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

long filc_native_zsys_set_mempolicy(filc_thread* my_thread, int mode, filc_ptr nodemask,
                                    unsigned long maxnode)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(mode);
    PAS_UNUSED_PARAM(nodemask);
    PAS_UNUSED_PARAM(maxnode);
    filc_internal_panic(NULL, "set_mempolicy not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    if (filc_ptr_ptr(nodemask)) {
        filc_check_read(
            nodemask,
            filc_mul_size(sizeof(unsigned long),
                          filc_add_size(maxnode, 8 * sizeof(unsigned long) - 1) /
                              (8 * sizeof(unsigned long))));
    }
    return FILC_SYSCALL(my_thread,
                        syscall(SYS_set_mempolicy, mode,
                                (const unsigned long *)filc_ptr_ptr(nodemask),
                                maxnode));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_posix_fadvise(filc_thread* my_thread, int fd, long base, long len, int advice)
{
    check_fd(fd);
    return FILC_SYSCALL(my_thread, posix_fadvise(fd, base, len, advice));
}

int filc_native_zsys_ppoll(filc_thread* my_thread, filc_ptr fds_ptr, unsigned long nfds,
                           filc_ptr to_ptr, filc_ptr mask_ptr)
{
    filc_check_write(fds_ptr, filc_mul_size(sizeof(struct pollfd), nfds));
    if (filc_ptr_ptr(to_ptr))
        filc_check_read(to_ptr, sizeof(struct timespec));
    sigset_t* sigmask = NULL;
    if (filc_ptr_ptr(mask_ptr)) {
        filc_check_user_sigset(mask_ptr, filc_read_access);
        sigmask = (sigset_t*)filc_bmalloc_allocate_tmp(my_thread, sizeof(sigset_t));
        filc_from_user_sigset((sigset_t*)filc_ptr_ptr(mask_ptr), sigmask);
    }
    return FILC_SYSCALL(my_thread, ppoll((struct pollfd*)filc_ptr_ptr(fds_ptr), nfds,
                                         (const struct timespec*)filc_ptr_ptr(to_ptr), sigmask));
}

int filc_native_zsys_wait4(filc_thread* my_thread, int pid, filc_ptr status_ptr, int options,
                           filc_ptr ru_ptr)
{
    if (filc_ptr_ptr(status_ptr))
        filc_check_write(status_ptr, sizeof(int));
    if (filc_ptr_ptr(ru_ptr))
        filc_check_write(ru_ptr, sizeof(struct rusage));
    return FILC_SYSCALL(my_thread, wait4(pid, (int*)filc_ptr_ptr(status_ptr), options,
                                         (struct rusage*)filc_ptr_ptr(ru_ptr)));
}

int filc_native_zsys_sigsuspend(filc_thread* my_thread, filc_ptr mask_ptr)
{
    sigset_t mask;
    filc_check_user_sigset(mask_ptr, filc_read_access);
    filc_from_user_sigset((sigset_t*)filc_ptr_ptr(mask_ptr), &mask);
    return FILC_SYSCALL(my_thread, sigsuspend(&mask));
}

typedef struct {
    unsigned long value;
    int the_errno;
} no_new_privs_data;

static void no_new_privs_handshake_callback(void* arg)
{
    no_new_privs_data* data = (no_new_privs_data*)arg;
    if (data->the_errno)
        return;
    int result = prctl(PR_SET_NO_NEW_PRIVS, data->value, 0, 0, 0);
    PAS_ASSERT(!result || result == -1);
    if (result < 0)
        data->the_errno = errno;
}

typedef struct {
    struct sock_fprog* fprog;
    int the_errno;
} set_seccomp_data;

static void set_seccomp_handshake_callback(void* arg)
{
    set_seccomp_data* data = (set_seccomp_data*)arg;
    if (data->the_errno)
        return;
    int result = prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, data->fprog, 0, 0);
    PAS_ASSERT(!result || result == -1);
    if (result < 0)
        data->the_errno = errno;
}

int filc_native_zsys_prctl(filc_thread* my_thread, int option, filc_cc_cursor* args)
{
    switch (option) {
    case PR_SET_DUMPABLE:
    case PR_SET_CHILD_SUBREAPER:
    case PR_SET_FPEMU:
    case PR_SET_KEEPCAPS:
    case PR_SET_SECUREBITS:
    case PR_SVE_SET_VL:
    case PR_SET_THP_DISABLE:
    case PR_SET_TIMING:
    case PR_SET_TSC: {
        unsigned long value = filc_cc_cursor_get_next_unsigned_long(my_thread, args);
        return FILC_SYSCALL(my_thread, prctl(option, value, 0, 0, 0));
    }

    case PR_SET_PDEATHSIG: {
        unsigned long value = filc_cc_cursor_get_next_unsigned_long(my_thread, args);
        FILC_CHECK(
            !is_unsafe_signal_for_kill(value),
            NULL,
            "cannot set signal %lu as PTHREADSIG.", value);
        return FILC_SYSCALL(my_thread, prctl(PR_SET_PDEATHSIG, value, 0, 0, 0));
    }

    case PR_SET_NO_NEW_PRIVS: {
        unsigned long value = filc_cc_cursor_get_next_unsigned_long(my_thread, args);
        size_t num_threads = filc_count_threads();
        FILC_CHECK(
            num_threads == 1,
            NULL,
            "cannot be multithreaded while doing PR_SET_NO_NEW_PRIVS (currently have %zu threads).",
            num_threads);
        filc_exit(my_thread);
        no_new_privs_data data;
        data.value = value;
        data.the_errno = 0;
        filc_runtime_threads_handshake(no_new_privs_handshake_callback, &data);
        no_new_privs_handshake_callback(&data);
        filc_enter(my_thread);
        if (data.the_errno) {
            filc_set_errno(data.the_errno);
            return -1;
        }
        return 0;
    }
        
    case PR_GET_SPECULATION_CTRL:
    case PR_SET_SPECULATION_CTRL: {
        unsigned long value1 = filc_cc_cursor_get_next_unsigned_long(my_thread, args);
        unsigned long value2 = filc_cc_cursor_get_next_unsigned_long(my_thread, args);
        unsigned long value3 = filc_cc_cursor_get_next_unsigned_long(my_thread, args);
        unsigned long value4 = filc_cc_cursor_get_next_unsigned_long(my_thread, args);
        return FILC_SYSCALL(my_thread, prctl(option, value1, value2, value3, value4));
    }

    case PR_SET_SECCOMP: {
        unsigned long mode = filc_cc_cursor_get_next_unsigned_long(my_thread, args);

        if (mode == SECCOMP_MODE_STRICT) {
            filc_internal_panic(
                NULL, "cannot PR_SET_SECCOMP SECCOMP_MODE_STRICT; that's currently too restrictive "
                "for the Fil-C runtime.");
        }

        if (mode == SECCOMP_MODE_FILTER) {
            size_t num_threads = filc_count_threads();
            FILC_CHECK(
                num_threads == 1,
                NULL,
                "cannot be multithreaded while doing PR_SET_SECCOMP (currently have %zu threads).",
                num_threads);
            
            filc_ptr fprog_ptr = filc_cc_cursor_get_next_ptr(my_thread, args);

            /* Validate the sock_fprog structure is readable */
            filc_check_read(fprog_ptr, sizeof(struct sock_fprog));
            struct sock_fprog* fprog = (struct sock_fprog*)filc_ptr_ptr(fprog_ptr);

            /* Load the filter pointer from the struct */
            filc_ptr filter_ptr = filc_load_ptr_at(my_thread, fprog_ptr, &fprog->filter);

            /* Validate the filter array is readable */
            if (fprog->len && filc_ptr_ptr(filter_ptr))
                filc_check_read(filter_ptr, filc_mul_size(sizeof(struct sock_filter), fprog->len));

            /* Now create a native sock_fprog pointing to the validated filter */
            struct sock_fprog native_fprog;
            native_fprog.len = fprog->len;
            native_fprog.filter = (struct sock_filter*)filc_ptr_ptr(filter_ptr);
            
            filc_exit(my_thread);
            set_seccomp_data data;
            data.fprog = &native_fprog;
            data.the_errno = 0;
            filc_runtime_threads_handshake(set_seccomp_handshake_callback, &data);
            set_seccomp_handshake_callback(&data);
            filc_enter(my_thread);
            if (data.the_errno) {
                filc_set_errno(data.the_errno);
                return -1;
            }
            return 0;
        }

        /* Unknown or unsupported mode */
        filc_set_errno(ENOSYS);
        return -1;
    }

    case PR_SET_NAME: {
        filc_ptr name_ptr = filc_cc_cursor_get_next_ptr(my_thread, args);
        char* name = filc_check_and_get_tmp_str(my_thread, name_ptr);
        int result = FILC_SYSCALL(my_thread, prctl(PR_SET_NAME, name, 0, 0, 0));
#if !PAS_COSMO
        if (!result && my_thread->carrier == filc_main_thread) {
            pid_t pid = getpid();
            if ((unsigned)pid != my_thread->tid) {
                char comm_buf[16];
                size_t comm_len = strnlen(name, 15);
                memcpy(comm_buf, name, comm_len);
                char comm_path[64];
                snprintf(comm_path, sizeof(comm_path), "/proc/self/task/%d/comm", (int)pid);
                int saved_errno = errno;
                filc_exit(my_thread);
                int fd = open(comm_path, O_WRONLY | O_CLOEXEC);
                if (fd >= 0) {
                    ssize_t ignored = write(fd, comm_buf, comm_len);
                    PAS_UNUSED_PARAM(ignored);
                    close(fd);
                }
                filc_enter(my_thread);
                errno = saved_errno;
            }
        }
#endif
        return result;
    }

    case PR_GET_NAME: {
        filc_ptr buf_ptr = filc_cc_cursor_get_next_ptr(my_thread, args);
        /* From TFM: "The buffer should allow space for up to 16 bytes; the returned string will be
           null-terminated." */
        filc_check_write(buf_ptr, 16);
        return FILC_SYSCALL(my_thread, prctl(PR_GET_NAME, (char*)filc_ptr_ptr(buf_ptr), 0, 0, 0));
    }

    case PR_GET_DUMPABLE:
    case PR_GET_NO_NEW_PRIVS:
    case PR_GET_SECCOMP:
    case PR_GET_TIMERSLACK:
    case PR_GET_FP_MODE:
    case PR_GET_IO_FLUSHER:
    case PR_GET_KEEPCAPS:
    case PR_GET_SECUREBITS:
    case PR_SVE_GET_VL:
    case PR_GET_TAGGED_ADDR_CTRL:
    case PR_GET_THP_DISABLE:
    case PR_GET_TIMING:
        return FILC_SYSCALL(my_thread, prctl(option, 0, 0, 0, 0));

    case PR_GET_ENDIAN:
    case PR_SET_ENDIAN:
    case PR_SET_TAGGED_ADDR_CTRL: /* FIXME: Support this on ARM64. */
    case PR_SET_UNALIGN:
    case PR_GET_UNALIGN:
        filc_set_errno(EINVAL);
        return -1;

    case PR_GET_FPEXC:
    case PR_GET_PDEATHSIG:
    case PR_GET_CHILD_SUBREAPER:
    case PR_GET_FPEMU:
    case PR_GET_TSC: {
        filc_ptr result_ptr = filc_cc_cursor_get_next_ptr(my_thread, args);
        filc_check_write(result_ptr, sizeof(int));
        return FILC_SYSCALL(my_thread, prctl(option, (int*)filc_ptr_ptr(result_ptr), 0, 0, 0));
    }

    default:
        filc_set_errno(ENOSYS);
        return -1;
    }
}

int filc_native_zsys_eventfd(filc_thread* my_thread, unsigned initval, int flags)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(initval);
    PAS_UNUSED_PARAM(flags);
    filc_internal_panic(NULL, "eventfd not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    return FILC_SYSCALL(my_thread, eventfd(initval, flags));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

long filc_native_zsys_listxattr(filc_thread* my_thread, filc_ptr path_ptr, filc_ptr list_ptr,
                                size_t size)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(path_ptr);
    PAS_UNUSED_PARAM(list_ptr);
    PAS_UNUSED_PARAM(size);
    filc_internal_panic(NULL, "listxattr not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    char* path = filc_check_and_get_tmp_str(my_thread, path_ptr);
    filc_check_write(list_ptr, size);
    return FILC_SYSCALL(my_thread, listxattr(path, (char*)filc_ptr_ptr(list_ptr), size));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

long filc_native_zsys_llistxattr(filc_thread* my_thread, filc_ptr path_ptr, filc_ptr list_ptr,
                                 size_t size)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(path_ptr);
    PAS_UNUSED_PARAM(list_ptr);
    PAS_UNUSED_PARAM(size);
    filc_internal_panic(NULL, "llistxattr not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    char* path = filc_check_and_get_tmp_str(my_thread, path_ptr);
    filc_check_write(list_ptr, size);
    return FILC_SYSCALL(my_thread, llistxattr(path, (char*)filc_ptr_ptr(list_ptr), size));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

long filc_native_zsys_flistxattr(filc_thread* my_thread, int fd, filc_ptr list_ptr, size_t size)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(fd);
    PAS_UNUSED_PARAM(list_ptr);
    PAS_UNUSED_PARAM(size);
    filc_internal_panic(NULL, "flistxattr not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    check_fd(fd);
    filc_check_write(list_ptr, size);
    return FILC_SYSCALL(my_thread, flistxattr(fd, (char*)filc_ptr_ptr(list_ptr), size));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_landlock_create_ruleset(filc_thread* my_thread, filc_ptr attr_ptr, size_t size,
                                             unsigned flags)
{
    filc_check_read(attr_ptr, size);
#if PAS_COSMO
    return FILC_SYSCALL(
        my_thread,
        landlock_create_ruleset((const struct landlock_ruleset_attr*)filc_ptr_ptr(attr_ptr),
                                size, flags));
#else /* PAS_COSMO -> so !PAS_COSMO */
    return FILC_SYSCALL(my_thread, syscall(SYS_landlock_create_ruleset, filc_ptr_ptr(attr_ptr), size,
                                           flags));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_landlock_add_rule(filc_thread* my_thread, int fd, int rule_type,
                                       filc_ptr rule_attr_ptr, unsigned flags)
{
    check_fd(fd);
    switch (rule_type) {
    case LANDLOCK_RULE_PATH_BENEATH:
        filc_check_read(rule_attr_ptr, sizeof(struct landlock_path_beneath_attr));
        break;

    default:
        filc_set_errno(ENOSYS);
        return -1;
    }
#if PAS_COSMO
    return FILC_SYSCALL(my_thread,
                        landlock_add_rule(fd, rule_type, filc_ptr_ptr(rule_attr_ptr), flags));
#else /* PAS_COSMO -> so !PAS_COSMO */
    return FILC_SYSCALL(my_thread, syscall(SYS_landlock_add_rule, fd, rule_type,
                                           filc_ptr_ptr(rule_attr_ptr), flags));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_landlock_restrict_self(filc_thread* my_thread, int fd, unsigned flags)
{
    check_fd(fd);
#if PAS_COSMO
    return FILC_SYSCALL(my_thread, landlock_restrict_self(fd, flags));
#else /* PAS_COSMO -> so !PAS_COSMO */
    return FILC_SYSCALL(my_thread, syscall(SYS_landlock_restrict_self, fd, flags));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_perf_event_open(filc_thread* my_thread, filc_ptr attr_ptr, int pid, int cpu,
                                     int fd, unsigned long flags)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(attr_ptr);
    PAS_UNUSED_PARAM(pid);
    PAS_UNUSED_PARAM(cpu);
    PAS_UNUSED_PARAM(fd);
    PAS_UNUSED_PARAM(flags);
    filc_internal_panic(NULL, "perf_event_open not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    check_fd(fd);
    filc_ptr size_ptr = filc_ptr_with_offset(attr_ptr, PAS_OFFSETOF(struct perf_event_attr, size));
    filc_check_read(size_ptr, sizeof(unsigned));
    unsigned size = *(unsigned*)filc_ptr_ptr(size_ptr);
    /* I don't know if the kernel might write to the attr, so I assume it will. */
    filc_check_write(attr_ptr, size);
    return FILC_SYSCALL(my_thread, syscall(SYS_perf_event_open, filc_ptr_ptr(attr_ptr), pid, cpu, fd,
                                           flags));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

filc_ptr filc_native_zsys_mremap(filc_thread* my_thread, filc_ptr old_address_ptr, size_t old_size,
                                 size_t new_size, int flags, filc_ptr new_address_ptr)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(old_address_ptr);
    PAS_UNUSED_PARAM(old_size);
    PAS_UNUSED_PARAM(new_size);
    PAS_UNUSED_PARAM(flags);
    PAS_UNUSED_PARAM(new_address_ptr);
    filc_internal_panic(NULL, "mremap not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    static const bool verbose = false;
    
    /* NOTE: Because of how we handle private mappings (see comment below), we have to catch all cases
       of EINVAL proactively. */
    
    if (!pas_is_aligned((uintptr_t)filc_ptr_ptr(old_address_ptr), pas_real_page_size()) ||
        !pas_is_aligned((uintptr_t)filc_ptr_ptr(new_address_ptr), pas_real_page_size())) {
        filc_set_errno(EINVAL);
        return mmap_error_result();
    }
    
    if ((flags & ~(MREMAP_MAYMOVE | MREMAP_FIXED | MREMAP_DONTUNMAP))) {
        filc_set_errno(EINVAL);
        return mmap_error_result();
    }

    /* We don't support DONTUNMAP, at least not yet. I'll have to think through the memory safety
       implications. */
    if ((flags & MREMAP_DONTUNMAP)) {
        filc_set_errno(ENOSYS);
        return mmap_error_result();
    }

    if (!old_size && !(flags & MREMAP_MAYMOVE)) {
        filc_set_errno(EINVAL);
        return mmap_error_result();
    }

    if (!new_size) {
        filc_set_errno(EINVAL);
        return mmap_error_result();
    }

    old_size = pas_round_up_to_power_of_2(old_size, pas_real_page_size());
    new_size = pas_round_up_to_power_of_2(new_size, pas_real_page_size());

    /* If we're mremaping with !old_size then we still need the pointer to point at a page in the
       mmap, and since the pointer must be page-aligned, then it follows that there must always be
       at least a page available. */
    filc_check_write(old_address_ptr, pas_max_uintptr(old_size, pas_real_page_size()));
    check_mmap(old_address_ptr);

    if ((flags & MREMAP_FIXED)) {
        if (!(flags & MREMAP_MAYMOVE)) {
            filc_set_errno(EINVAL);
            return mmap_error_result();
        }
        filc_check_write(new_address_ptr, new_size);
        check_mmap(new_address_ptr);
    } else if ((flags & MREMAP_MAYMOVE)) {
        new_address_ptr = filc_ptr_create_with_object(
            my_thread, allocate_aligned_impl(
                my_thread, new_size, pas_real_page_size(), FILC_OBJECT_FLAG_MMAP,
                filc_exit_allowed, NULL));
    } else {
        if (new_size > filc_ptr_available(old_address_ptr)) {
            filc_set_errno(ENOMEM);
            return mmap_error_result();
        }
        new_address_ptr = old_address_ptr;
    }

    if (verbose) {
        pas_log("mremapping from %p...%p (%zu bytes) to %p...%p (%zu bytes).\n",
                filc_ptr_ptr(old_address_ptr), (char*)filc_ptr_ptr(old_address_ptr) + old_size,
                old_size,
                filc_ptr_ptr(new_address_ptr), (char*)filc_ptr_ptr(new_address_ptr) + new_size,
                new_size);
    }

    /* We cannot just simply mremap, because that will kill the old mapping. We cannot kill the old
       mapping, because if we do, we immediately create a possibility of a memory safety bug where
       some other thread asks the GC for memory and the GC mmaps something in the hole created by the
       mremap.
       
       For shared mappings, I think the fix is to always pas zero as the old_size to mremap.
       
       For private mappings, we'll have an answer eventually that involves doing something smart if
       mremap fails. Or something. See big ass comment below.
    
       Wacky! */

    /* FIXME: It would be great to filc_free() the old mapping. We should do that right before
       filc_unmapping, and we need to be entered to do it. */
    
    filc_exit(my_thread);
    void* result;
    if ((flags & MREMAP_MAYMOVE)) {
        result = mremap(filc_ptr_ptr(old_address_ptr), 0, new_size,
                        MREMAP_MAYMOVE | MREMAP_FIXED, filc_ptr_ptr(new_address_ptr));
        PAS_ASSERT(result == filc_ptr_ptr(new_address_ptr) || result == (void*)(intptr_t)-1);
        if (result == filc_ptr_ptr(new_address_ptr)) {
            /* We did a mremap with old_size == 0, so now we have to unmap the old mapping to simulate
               mremap with old_size != 0. */
            filc_unmap(filc_ptr_ptr(old_address_ptr), old_size);
        } else {
            PAS_ASSERT(result == (void*)(intptr_t)-1);
            if (errno == EINVAL) {
                /* We must have a private mapping.
                 
                   We could handle this, but it'll be super weird.
                
                   Things that don't work:
                
                   - We can't just create a new mapping. For anonymous mappings, we wouldn't be
                     creating a copy of the mapping with the right protections, and then we'd have to
                     copy the contents and that sounds expensive. For private mappings, we wouldn't
                     (easily or even practically) figure out what file to map. The file descriptor is
                     possibly closed by now.
                
                   - We can't stop the world and call mremap, and then refill the unmapped part with
                     a private fixed anonymous mapping. In a stopped world, any thread may still be
                     executing any code in yolomusl as well as some subset of code in libpas. Maybe
                     the libpas code we're executing won't call mmap, but I feel like I'd have to do
                     an audit to be sure. Weirdly, the runtime's implementation of user mmap would be
                     fine (it's calling mmap fixed after allocating memory while entered). The
                     yolomusl code could be executing mmap, for example in the implementation of
                     pthread_create(). There may be other places. So, stopping the world isn't enough.
                
                   - Switch the munmap implementation back to soft handshaking, and have mmap objects
                     be allocated directly with mmap, not under verse heap control. Make it so they
                     have a special mark bit, not managed by the verse heap. In that world, it's fine
                     if mremap deletes the mapping. We would have handshaked first to make sure that
                     everyone knows it's free. But this doesn't work for mremap of a subset of the
                     allocated mapping. It also doesn't work for munmap of a subset of the mapping.
                     So, that seems like a regression.

                   Something that might work:
                
                   - Give yolomusl a lock that it locks around mmap/mremap calls. Then, in here, we
                     grab that lock, call mremap, and then immediately mmap a fixed anonymous mapping
                     in the hole we created.
                
                   However, mremap is mostly just used in:
                
                   - Memory management implementations. We expect folks to just use zgc_alloc/zgc_free
                     because they're just calling malloc/free, and if they write their own malloc,
                     then that's bad for them (they might panic, and if they don't, they're getting
                     suboptimal protection). So, we don't expect to see these kinds of calls.
                
                   - Shared file mapping scenarios. This is when mremap is really the most useful. We
                     handle that case!
                   
                   In other words, I cannot think of (and haven't seen) a use case for CoW mappings
                   (i.e. private mapping that isn't anonymous).
                
                   But if I ever find a use of mremap for private mappings (either anonymous or CoW)
                   then I guess I'll have to add the yolomusl lock, or else think of something
                   smarter. */
                errno = ENOSYS;
            }
        }
    } else {
        PAS_ASSERT(!(flags & MREMAP_MAYMOVE));
        PAS_ASSERT(new_size <= filc_ptr_available(old_address_ptr));
        PAS_ASSERT(filc_ptr_ptr(new_address_ptr) == filc_ptr_ptr(old_address_ptr));
        if (new_size > old_size) {
            /* This is the simplest case. We know that we can enlarge the mapping in place, so there
               isn't anything being unmapped. This is the one case where we can just directly use
               mremap.
            
               Except we can't. This case never works. We'll only come here if we had previously
               shrunk the mapping, which means that the space beyond the mapping is mapped anonymous
               private. So, this mremap always fails with ENOMEM. */
            result = mremap(filc_ptr_ptr(old_address_ptr), old_size, new_size, 0);
        } else if (old_size > new_size) {
            filc_unmap((char*)filc_ptr_ptr(old_address_ptr) + new_size, old_size - new_size);
            result = filc_ptr_ptr(new_address_ptr);
        } else {
            PAS_ASSERT(old_size == new_size);
            errno = 0;
            result = filc_ptr_ptr(new_address_ptr);
        }
    }
    PAS_ASSERT(result == filc_ptr_ptr(new_address_ptr) || result == (void*)(intptr_t)-1);
    int my_errno = errno;
    filc_enter(my_thread);

    if (result == filc_ptr_ptr(new_address_ptr)) {
        filc_check_write(new_address_ptr, new_size); /* Make sure someone didn't munmap
                                                        concurrently. */
        return new_address_ptr;
    }

    PAS_ASSERT(result == (void*)(uintptr_t)-1);

    filc_set_errno(errno);
    return mmap_error_result();
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_signalfd(filc_thread* my_thread, int fd, filc_ptr mask_ptr, int flags)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(fd);
    PAS_UNUSED_PARAM(mask_ptr);
    PAS_UNUSED_PARAM(flags);
    filc_internal_panic(NULL, "signalfd not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    filc_check_user_sigset(mask_ptr, filc_read_access);
    sigset_t set;
    filc_from_user_sigset((sigset_t*)filc_ptr_ptr(mask_ptr), &set);
    int sig;
    for (sig = 1; sig <= FILC_MAX_USER_SIGNUM; ++sig) {
        if (is_unsafe_signal_for_handlers(sig))
            PAS_ASSERT(!sigdelsetyolo(&set, sig));
    }
    return FILC_SYSCALL(my_thread, signalfd(fd, &set, flags));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_clock_nanosleep(filc_thread* my_thread, int clockid, int flags, filc_ptr req_ptr,
                                     filc_ptr rem_ptr)
{
    if (filc_ptr_ptr(req_ptr))
        filc_check_read(req_ptr, sizeof(struct timespec));
    if (filc_ptr_ptr(rem_ptr))
        filc_check_write(rem_ptr, sizeof(struct timespec));
    return FILC_SYSCALL(my_thread, clock_nanosleep(clockid, flags,
                                                   (const struct timespec*)filc_ptr_ptr(req_ptr),
                                                   (struct timespec*)filc_ptr_ptr(rem_ptr)));
}

int filc_native_zsys_posix_fallocate(filc_thread* my_thread, int fd, long offset, long len)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(fd);
    PAS_UNUSED_PARAM(offset);
    PAS_UNUSED_PARAM(len);
    filc_internal_panic(NULL, "posix_fallocate not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    return FILC_SYSCALL(my_thread, posix_fallocate(fd, offset, len));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

/* sigaltstack() is deliberately not supported in Fil-C, and that is
    intentional rather than an oversight.  There is no way to make an
    alternate signal stack safe without a tremendous amount of work: there is
    no way for us to trust the stack buffer passed by the user (they could
    point it anywhere, with any size or alignment), and even if we did trust
    it, we would have to teach the GC to also scan that stack, since FUGC
    would otherwise miss every pointer that lives only on the alternate
    stack.  Anything in pizlonated code that needs an alternate signal stack
    should redesign instead.  See filc_syslib.c's __sigaltstack slot for the
    graceful-failure path that the Syslib hand-off table uses. */
int filc_native_zsys_sigaltstack(filc_thread* my_thread, filc_ptr ss_ptr, filc_ptr old_ss_ptr)
{
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(ss_ptr);
    PAS_UNUSED_PARAM(old_ss_ptr);
    filc_internal_panic(NULL, "sigaltstack not supported.");
    return -1;
}

unsigned filc_native_zsys_alarm(filc_thread* my_thread, unsigned seconds)
{
    filc_exit(my_thread);
    unsigned result = alarm(seconds);
    filc_enter(my_thread);
    return result;
}

int filc_native_zsys_close_range_impl(filc_thread* my_thread, unsigned first, unsigned last,
                                      int flags)
{
#if PAS_GLIBC || PAS_COSMO
    /* NOTE: In those cases where glibc provides a wrapper for a syscall, we call the wrapper rather
       than using syscall(2). This has some benefits:
       
       - It allows for the possibility that glibc's wrapper does something interesting other than just
         making the syscall.
       
       - It gives us compile-time type checking for our arguments to the syscall.
       
       On the other hand, it means that we deprive musl builds of these syscalls. So, this is a
       decision that might get revisited. */
    return FILC_SYSCALL(my_thread, close_range(first, last, flags));
#else /* PAS_GLIBC || PAS_COSMO -> so !PAS_GLIBC && !PAS_COSMO */
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(first);
    PAS_UNUSED_PARAM(last);
    PAS_UNUSED_PARAM(flags);
    filc_internal_panic(NULL, "close_range not supported.");
    return -1;
#endif /* PAS_GLIBC || PAS_COSMO -> so end of !PAS_GLIBC && !PAS_COSMO */
}

int filc_native_zsys_dup3_impl(filc_thread* my_thread, int oldfd, int newfd, int flags)
{
    return FILC_SYSCALL(my_thread, dup3(oldfd, newfd, flags));
}

int filc_native_zsys_pipe2(filc_thread* my_thread, filc_ptr fds_ptr, int flags)
{
    filc_check_write(fds_ptr, sizeof(int) * 2);
    return FILC_SYSCALL(my_thread, pipe2((int*)filc_ptr_ptr(fds_ptr), flags));
}

ssize_t filc_native_zsys_readlinkat(filc_thread* my_thread, int dirfd, filc_ptr pathname_ptr,
                                    filc_ptr buf_ptr, size_t bufsize)
{
    char* pathname = filc_check_and_get_tmp_str(my_thread, pathname_ptr);
    filc_check_write(buf_ptr, bufsize);
    return FILC_SYSCALL(my_thread, readlinkat(dirfd, pathname, (char*)filc_ptr_ptr(buf_ptr),
                                              bufsize));
}

int filc_native_zsys_symlinkat(filc_thread* my_thread, filc_ptr target_ptr, int newdirfd,
                               filc_ptr linkpath_ptr)
{
    char* target = filc_check_and_get_tmp_str(my_thread, target_ptr);
    char* linkpath = filc_check_and_get_tmp_str(my_thread, linkpath_ptr);
    return FILC_SYSCALL(my_thread, symlinkat(target, newdirfd, linkpath));
}

ssize_t filc_native_zsys_getxattr(filc_thread* my_thread, filc_ptr path_ptr, filc_ptr name_ptr,
                                  filc_ptr value_ptr, size_t size)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(path_ptr);
    PAS_UNUSED_PARAM(name_ptr);
    PAS_UNUSED_PARAM(value_ptr);
    PAS_UNUSED_PARAM(size);
    filc_internal_panic(NULL, "getxattr not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    char* path = filc_check_and_get_tmp_str(my_thread, path_ptr);
    char* name = filc_check_and_get_tmp_str(my_thread, name_ptr);
    filc_check_write(value_ptr, size);
    return FILC_SYSCALL(my_thread, getxattr(path, name, filc_ptr_ptr(value_ptr), size));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

ssize_t filc_native_zsys_lgetxattr(filc_thread* my_thread, filc_ptr path_ptr, filc_ptr name_ptr,
                                   filc_ptr value_ptr, size_t size)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(path_ptr);
    PAS_UNUSED_PARAM(name_ptr);
    PAS_UNUSED_PARAM(value_ptr);
    PAS_UNUSED_PARAM(size);
    filc_internal_panic(NULL, "lgetxattr not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    char* path = filc_check_and_get_tmp_str(my_thread, path_ptr);
    char* name = filc_check_and_get_tmp_str(my_thread, name_ptr);
    filc_check_write(value_ptr, size);
    return FILC_SYSCALL(my_thread, lgetxattr(path, name, filc_ptr_ptr(value_ptr), size));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

ssize_t filc_native_zsys_fgetxattr(filc_thread* my_thread, int fd, filc_ptr name_ptr,
                                   filc_ptr value_ptr, size_t size)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(fd);
    PAS_UNUSED_PARAM(name_ptr);
    PAS_UNUSED_PARAM(value_ptr);
    PAS_UNUSED_PARAM(size);
    filc_internal_panic(NULL, "fgetxattr not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    char* name = filc_check_and_get_tmp_str(my_thread, name_ptr);
    filc_check_write(value_ptr, size);
    return FILC_SYSCALL(my_thread, fgetxattr(fd, name, filc_ptr_ptr(value_ptr), size));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_removexattr(filc_thread* my_thread, filc_ptr path_ptr, filc_ptr name_ptr)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(path_ptr);
    PAS_UNUSED_PARAM(name_ptr);
    filc_internal_panic(NULL, "removexattr not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    char* path = filc_check_and_get_tmp_str(my_thread, path_ptr);
    char* name = filc_check_and_get_tmp_str(my_thread, name_ptr);
    return FILC_SYSCALL(my_thread, removexattr(path, name));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_lremovexattr(filc_thread* my_thread, filc_ptr path_ptr, filc_ptr name_ptr)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(path_ptr);
    PAS_UNUSED_PARAM(name_ptr);
    filc_internal_panic(NULL, "lremovexattr not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    char* path = filc_check_and_get_tmp_str(my_thread, path_ptr);
    char* name = filc_check_and_get_tmp_str(my_thread, name_ptr);
    return FILC_SYSCALL(my_thread, lremovexattr(path, name));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_fremovexattr(filc_thread* my_thread, int fd, filc_ptr name_ptr)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(fd);
    PAS_UNUSED_PARAM(name_ptr);
    filc_internal_panic(NULL, "fremovexattr not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    char* name = filc_check_and_get_tmp_str(my_thread, name_ptr);
    return FILC_SYSCALL(my_thread, fremovexattr(fd, name));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_setxattr(filc_thread* my_thread, filc_ptr path_ptr, filc_ptr name_ptr,
                              filc_ptr value_ptr, size_t size, int flags)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(path_ptr);
    PAS_UNUSED_PARAM(name_ptr);
    PAS_UNUSED_PARAM(value_ptr);
    PAS_UNUSED_PARAM(size);
    PAS_UNUSED_PARAM(flags);
    filc_internal_panic(NULL, "setxattr not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    char* path = filc_check_and_get_tmp_str(my_thread, path_ptr);
    char* name = filc_check_and_get_tmp_str(my_thread, name_ptr);
    filc_check_read(value_ptr, size);
    return FILC_SYSCALL(my_thread, setxattr(path, name, filc_ptr_ptr(value_ptr), size, flags));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_lsetxattr(filc_thread* my_thread, filc_ptr path_ptr, filc_ptr name_ptr,
                               filc_ptr value_ptr, size_t size, int flags)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(path_ptr);
    PAS_UNUSED_PARAM(name_ptr);
    PAS_UNUSED_PARAM(value_ptr);
    PAS_UNUSED_PARAM(size);
    PAS_UNUSED_PARAM(flags);
    filc_internal_panic(NULL, "lsetxattr not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    char* path = filc_check_and_get_tmp_str(my_thread, path_ptr);
    char* name = filc_check_and_get_tmp_str(my_thread, name_ptr);
    filc_check_read(value_ptr, size);
    return FILC_SYSCALL(my_thread, lsetxattr(path, name, filc_ptr_ptr(value_ptr), size, flags));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_fsetxattr(filc_thread* my_thread, int fd, filc_ptr name_ptr, filc_ptr value_ptr,
                               size_t size, int flags)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(fd);
    PAS_UNUSED_PARAM(name_ptr);
    PAS_UNUSED_PARAM(value_ptr);
    PAS_UNUSED_PARAM(size);
    PAS_UNUSED_PARAM(flags);
    filc_internal_panic(NULL, "fsetxattr not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    char* name = filc_check_and_get_tmp_str(my_thread, name_ptr);
    filc_check_read(value_ptr, size);
    return FILC_SYSCALL(my_thread, fsetxattr(fd, name, filc_ptr_ptr(value_ptr), size, flags));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_getdomainname(filc_thread* my_thread, filc_ptr name_ptr, size_t len)
{
    filc_check_write(name_ptr, len);
    return FILC_SYSCALL(my_thread, getdomainname((char*)filc_ptr_ptr(name_ptr), len));
}

int filc_native_zsys_setdomainname(filc_thread* my_thread, filc_ptr name_ptr, size_t len)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(name_ptr);
    PAS_UNUSED_PARAM(len);
    filc_internal_panic(NULL, "setdomainname not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    filc_check_read(name_ptr, len);
    return FILC_SYSCALL(my_thread, setdomainname((const char*)filc_ptr_ptr(name_ptr), len));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_gethostname(filc_thread* my_thread, filc_ptr name_ptr, size_t len)
{
    filc_check_write(name_ptr, len);
    return FILC_SYSCALL(my_thread, gethostname((char*)filc_ptr_ptr(name_ptr), len));
}

int filc_native_zsys_sethostname(filc_thread* my_thread, filc_ptr name_ptr, size_t len)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(name_ptr);
    PAS_UNUSED_PARAM(len);
    filc_internal_panic(NULL, "sethostname not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    filc_check_read(name_ptr, len);
    return FILC_SYSCALL(my_thread, sethostname((const char*)filc_ptr_ptr(name_ptr), len));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_remap_file_pages(filc_thread* my_thread, filc_ptr addr_ptr, size_t size,
                                      int user_prot, size_t pgoff, int flags)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(addr_ptr);
    PAS_UNUSED_PARAM(size);
    PAS_UNUSED_PARAM(user_prot);
    PAS_UNUSED_PARAM(pgoff);
    PAS_UNUSED_PARAM(flags);
    filc_internal_panic(NULL, "remap_file_pages not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    int prot;
    if (!from_user_prot(user_prot, &prot)) {
        filc_set_errno(EINVAL);
        return -1;
    }
    filc_check_write(addr_ptr, size);
    check_mmap(addr_ptr);
    return FILC_SYSCALL(my_thread, remap_file_pages(filc_ptr_ptr(addr_ptr), size, user_prot, pgoff,
                                                    flags));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_swapon(filc_thread* my_thread, filc_ptr path_ptr, int flags)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(path_ptr);
    PAS_UNUSED_PARAM(flags);
    filc_internal_panic(NULL, "swapon not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    char* path = filc_check_and_get_tmp_str(my_thread, path_ptr);
    return FILC_SYSCALL(my_thread, swapon(path, flags));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_swapoff(filc_thread* my_thread, filc_ptr path_ptr)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(path_ptr);
    filc_internal_panic(NULL, "swapoff not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    char* path = filc_check_and_get_tmp_str(my_thread, path_ptr);
    return FILC_SYSCALL(my_thread, swapoff(path));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_syncfs(filc_thread* my_thread, int fd)
{
    return FILC_SYSCALL(my_thread, syncfs(fd));
}

int filc_native_zsys_vhangup(filc_thread* my_thread)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    filc_internal_panic(NULL, "vhangup not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    return FILC_SYSCALL(my_thread, vhangup());
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

#ifdef __x86_64__

int filc_native_zsys_ioperm(filc_thread* my_thread, unsigned long form, unsigned long num,
                            int turn_on)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(form);
    PAS_UNUSED_PARAM(num);
    PAS_UNUSED_PARAM(turn_on);
    filc_internal_panic(NULL, "ioperm not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    return FILC_SYSCALL(my_thread, ioperm(form, num, turn_on));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_iopl(filc_thread* my_thread, int level)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(level);
    filc_internal_panic(NULL, "iopl not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    return FILC_SYSCALL(my_thread, iopl(level));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

#endif

int filc_native_zsys_personality(filc_thread* my_thread, unsigned long persona)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(persona);
    filc_internal_panic(NULL, "personality not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    return FILC_SYSCALL(my_thread, personality(persona));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_setfsgid(filc_thread* my_thread, unsigned fsgid)
{
    return FILC_SYSCALL(my_thread, setfsgid(fsgid));
}

int filc_native_zsys_setfsuid(filc_thread* my_thread, unsigned fsuid)
{
    return FILC_SYSCALL(my_thread, setfsuid(fsuid));
}

#ifdef __x86_64__

/* We have to declare this ourselves but libc promises to implement it. Also, its signature is usually
   something like arch_prctl(int, unsigned long), but using void* is more convenient for us. */
int arch_prctl(int code, void* addr);

int filc_native_zsys_arch_prctl(filc_thread* my_thread, int code, filc_ptr addr_ptr)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(code);
    PAS_UNUSED_PARAM(addr_ptr);
    filc_internal_panic(NULL, "arch_prctl not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    switch (code) {
    case ARCH_SET_CPUID:
        break;
    case ARCH_GET_CPUID:
    case ARCH_GET_FS:
    case ARCH_GET_GS:
        filc_check_write(addr_ptr, sizeof(unsigned long));
        break;
    case ARCH_SET_FS:
        filc_safety_panic(NULL, "cannot arch_prctl(ARCH_SET_FS).");
        break;
    case ARCH_SET_GS:
        filc_safety_panic(NULL, "cannot arch_prctl(ARCH_SET_GS).");
        break;
    default:
        filc_set_errno(EINVAL);
        return -1;
    }
    return FILC_SYSCALL(my_thread, arch_prctl(code, filc_ptr_ptr(addr_ptr)));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_modify_ldt(filc_thread* my_thread, int func, filc_ptr ptr,
                                unsigned long bytecount)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(func);
    PAS_UNUSED_PARAM(ptr);
    PAS_UNUSED_PARAM(bytecount);
    filc_internal_panic(NULL, "modify_ldt not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    FILC_CHECK(
        !func,
        NULL,
        "modify_ldt with func != 0 not allowed.");
    filc_check_write(ptr, bytecount);
    return FILC_SYSCALL(my_thread, syscall(SYS_modify_ldt, 0, filc_ptr_ptr(ptr), bytecount));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

#endif

struct user_cap_header {
    unsigned version;
    int pid;
};

struct user_cap_data {
    unsigned effective;
    unsigned permitted;
    unsigned inheritable;
};

#define CAP_VERSION_1 0x19980330
#define CAP_VERSION_2 0x20071026
#define CAP_VERSION_3 0x20080522

#if !PAS_COSMO
/* Only used by the capget/capset forwarders, which panic under cosmo. */
static int get_preferred_version(filc_thread* my_thread, struct user_cap_header* header)
{
    header->version = CAP_VERSION_3;
    struct user_cap_data data[2];
    return FILC_SYSCALL(my_thread, syscall(SYS_capget, header, data));
}
#endif /* !PAS_COSMO */

int filc_native_zsys_capget(filc_thread* my_thread, filc_ptr header_ptr, filc_ptr data_ptr)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(header_ptr);
    PAS_UNUSED_PARAM(data_ptr);
    filc_internal_panic(NULL, "capget not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    filc_check_write(header_ptr, sizeof(struct user_cap_header));
    struct user_cap_header* header = (struct user_cap_header*)filc_ptr_ptr(header_ptr);
    if (filc_ptr_ptr(data_ptr)) {
        switch (header->version) {
        case CAP_VERSION_1:
            filc_check_write(data_ptr, sizeof(struct user_cap_data));
            break;
        case CAP_VERSION_2:
        case CAP_VERSION_3:
            filc_check_write(data_ptr, sizeof(struct user_cap_data) * 2);
            break;
        default:
            return get_preferred_version(my_thread, header);
        }
    }
    return FILC_SYSCALL(my_thread, syscall(SYS_capget, header, filc_ptr_ptr(data_ptr)));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_capset(filc_thread* my_thread, filc_ptr header_ptr, filc_ptr data_ptr)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(header_ptr);
    PAS_UNUSED_PARAM(data_ptr);
    filc_internal_panic(NULL, "capset not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    filc_check_write(header_ptr, sizeof(struct user_cap_header));
    struct user_cap_header* header = (struct user_cap_header*)filc_ptr_ptr(header_ptr);
    if (filc_ptr_ptr(data_ptr)) {
        switch (header->version) {
        case CAP_VERSION_1:
            filc_check_read(data_ptr, sizeof(struct user_cap_data));
            break;
        case CAP_VERSION_2:
        case CAP_VERSION_3:
            filc_check_read(data_ptr, sizeof(struct user_cap_data) * 2);
            break;
        default:
            return get_preferred_version(my_thread, header);
        }
    }
    return FILC_SYSCALL(my_thread, syscall(SYS_capset, header, filc_ptr_ptr(data_ptr)));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_delete_module(filc_thread* my_thread, filc_ptr name_ptr, int flags)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(name_ptr);
    PAS_UNUSED_PARAM(flags);
    filc_internal_panic(NULL, "delete_module not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    char* name = filc_check_and_get_tmp_str(my_thread, name_ptr);
    return FILC_SYSCALL(my_thread, syscall(SYS_delete_module, name, flags));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_inotify_add_watch(filc_thread* my_thread, int fd, filc_ptr path_ptr,
                                       unsigned mask)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(fd);
    PAS_UNUSED_PARAM(path_ptr);
    PAS_UNUSED_PARAM(mask);
    filc_internal_panic(NULL, "inotify_add_watch not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    char* path = filc_check_and_get_tmp_str(my_thread, path_ptr);
    return FILC_SYSCALL(my_thread, inotify_add_watch(fd, path, mask));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

#if !PAS_GLIBC
/* musl's sys/mount.h doesn't have the mount API constants.  These values are from the kernel's
   UAPI (linux/mount.h) and glibc. */
#define FSCONFIG_SET_FLAG 0
#define FSCONFIG_SET_STRING 1
#define FSCONFIG_SET_BINARY 2
#define FSCONFIG_SET_PATH 3
#define FSCONFIG_SET_PATH_EMPTY 4
#define FSCONFIG_SET_FD 5
#define FSCONFIG_CMD_CREATE 6
#define FSCONFIG_CMD_RECONFIGURE 7
#endif

/* Kernel 6.6 added FSCONFIG_CMD_CREATE_EXCL.  Some libcs' headers don't have it yet (see also
   util-linux's mountutils.h).  Defining it even when the libc has it as an enum constant is
   harmless: the value is the same. */
#ifndef FSCONFIG_CMD_CREATE_EXCL
#define FSCONFIG_CMD_CREATE_EXCL 8
#endif

int filc_native_zsys_fsconfig(filc_thread* my_thread, int fd, unsigned cmd, filc_ptr key_ptr,
                              filc_ptr data_ptr, int aux)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(fd);
    PAS_UNUSED_PARAM(cmd);
    PAS_UNUSED_PARAM(key_ptr);
    PAS_UNUSED_PARAM(data_ptr);
    PAS_UNUSED_PARAM(aux);
    filc_internal_panic(NULL, "fsconfig not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    void* data = NULL;
    bool need_key = true;
    switch (cmd) {
    case FSCONFIG_SET_FLAG:
        FILC_CHECK(
            !filc_ptr_ptr(data_ptr),
            NULL,
            "data must be NULL for FSCONFIG_SET_FLAG.");
        FILC_CHECK(
            !aux,
            NULL,
            "aux must be 0 for FSCONFIG_SET_FLAG.");
        break;
    case FSCONFIG_SET_STRING:
        FILC_CHECK(
            !aux,
            NULL,
            "aux must be 0 for FSCONFIG_SET_STRING.");
        data = filc_check_and_get_tmp_str(my_thread, data_ptr);
        break;
    case FSCONFIG_SET_BINARY:
        filc_check_read(data_ptr, aux);
        data = filc_ptr_ptr(data_ptr);
        break;
    case FSCONFIG_SET_PATH:
    case FSCONFIG_SET_PATH_EMPTY:
        data = filc_check_and_get_tmp_str(my_thread, data_ptr);
        break;
    case FSCONFIG_SET_FD:
        FILC_CHECK(
            !filc_ptr_ptr(data_ptr),
            NULL,
            "data must be NULL for FSCONFIG_SET_FD.");
        break;
    case FSCONFIG_CMD_CREATE:
        need_key = false;
        FILC_CHECK(
            !filc_ptr_ptr(key_ptr),
            NULL,
            "key must be NULL for FSCONFIG_CMD_CREATE.");
        FILC_CHECK(
            !filc_ptr_ptr(data_ptr),
            NULL,
            "data must be NULL for FSCONFIG_CMD_CREATE.");
        FILC_CHECK(
            !aux,
            NULL,
            "aux must be 0 for FSCONFIG_CMD_CREATE.");
        break;
    case FSCONFIG_CMD_RECONFIGURE:
        need_key = false;
        FILC_CHECK(
            !filc_ptr_ptr(key_ptr),
            NULL,
            "key must be NULL for FSCONFIG_CMD_RECONFIGURE.");
        FILC_CHECK(
            !filc_ptr_ptr(data_ptr),
            NULL,
            "data must be NULL for FSCONFIG_CMD_RECONFIGURE.");
        FILC_CHECK(
            !aux,
            NULL,
            "aux must be 0 for FSCONFIG_CMD_RECONFIGURE.");
        break;
    case FSCONFIG_CMD_CREATE_EXCL:
        need_key = false;
        FILC_CHECK(
            !filc_ptr_ptr(key_ptr),
            NULL,
            "key must be NULL for FSCONFIG_CMD_CREATE_EXCL.");
        FILC_CHECK(
            !filc_ptr_ptr(data_ptr),
            NULL,
            "data must be NULL for FSCONFIG_CMD_CREATE_EXCL.");
        FILC_CHECK(
            !aux,
            NULL,
            "aux must be 0 for FSCONFIG_CMD_CREATE_EXCL.");
        break;
    default:
        filc_set_errno(EINVAL);
        return -1;
    }
    char* key = NULL;
    if (need_key)
        key = filc_check_and_get_tmp_str(my_thread, key_ptr);
#if PAS_GLIBC
    return FILC_SYSCALL(my_thread, fsconfig(fd, cmd, key, data, aux));
#else
    return FILC_SYSCALL(my_thread, syscall(SYS_fsconfig, fd, cmd, key, data, aux));
#endif
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_fsmount(filc_thread* my_thread, int fd, unsigned flags, unsigned ms_flags)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(fd);
    PAS_UNUSED_PARAM(flags);
    PAS_UNUSED_PARAM(ms_flags);
    filc_internal_panic(NULL, "fsmount not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
#if PAS_GLIBC
    return FILC_SYSCALL(my_thread, fsmount(fd, flags, ms_flags));
#else
    return FILC_SYSCALL(my_thread, syscall(SYS_fsmount, fd, flags, ms_flags));
#endif
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_fsopen(filc_thread* my_thread, filc_ptr name_ptr, unsigned flags)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(name_ptr);
    PAS_UNUSED_PARAM(flags);
    filc_internal_panic(NULL, "fsopen not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    char* name = filc_check_and_get_tmp_str(my_thread, name_ptr);
#if PAS_GLIBC
    return FILC_SYSCALL(my_thread, fsopen(name, flags));
#else
    return FILC_SYSCALL(my_thread, syscall(SYS_fsopen, name, flags));
#endif
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_fspick(filc_thread* my_thread, int fd, filc_ptr path_ptr, unsigned flags)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(fd);
    PAS_UNUSED_PARAM(path_ptr);
    PAS_UNUSED_PARAM(flags);
    filc_internal_panic(NULL, "fspick not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    char* path = filc_check_and_get_tmp_str(my_thread, path_ptr);
#if PAS_GLIBC
    return FILC_SYSCALL(my_thread, fspick(fd, path, flags));
#else
    return FILC_SYSCALL(my_thread, syscall(SYS_fspick, fd, path, flags));
#endif
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_init_module(filc_thread* my_thread, filc_ptr module_image_ptr, unsigned long len,
                                 filc_ptr param_values_ptr)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(module_image_ptr);
    PAS_UNUSED_PARAM(len);
    PAS_UNUSED_PARAM(param_values_ptr);
    filc_internal_panic(NULL, "init_module not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    filc_check_read(module_image_ptr, len);
    char* param_values = filc_check_and_get_tmp_str(my_thread, param_values_ptr);
    return FILC_SYSCALL(my_thread, syscall(SYS_init_module, filc_ptr_ptr(module_image_ptr), len,
                                           param_values));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_finit_module(filc_thread* my_thread, int fd, filc_ptr param_values_ptr,
                                  int flags)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(fd);
    PAS_UNUSED_PARAM(param_values_ptr);
    PAS_UNUSED_PARAM(flags);
    filc_internal_panic(NULL, "finit_module not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    char* param_values = filc_check_and_get_tmp_str(my_thread, param_values_ptr);
    return FILC_SYSCALL(my_thread, syscall(SYS_finit_module, fd, param_values, flags));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_inotify_rm_watch(filc_thread* my_thread, int fd, int wd)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(fd);
    PAS_UNUSED_PARAM(wd);
    filc_internal_panic(NULL, "inotify_rm_watch not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    return FILC_SYSCALL(my_thread, inotify_rm_watch(fd, wd));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_inotify_init(filc_thread* my_thread)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    filc_internal_panic(NULL, "inotify_init not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    return FILC_SYSCALL(my_thread, inotify_init());
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_inotify_init1(filc_thread* my_thread, int flags)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(flags);
    filc_internal_panic(NULL, "inotify_init1 not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    return FILC_SYSCALL(my_thread, inotify_init1(flags));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_syslog(filc_thread* my_thread, int type, filc_ptr buf_ptr, int len)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(type);
    PAS_UNUSED_PARAM(buf_ptr);
    PAS_UNUSED_PARAM(len);
    filc_internal_panic(NULL, "syslog not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    if (type != 8) /* 8 = SYSLOG_ACTION_CONSOLE_LEVEL */
        filc_check_write(buf_ptr, len);
    return FILC_SYSCALL(my_thread, klogctl(type, (char*)filc_ptr_ptr(buf_ptr), len));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_mount(filc_thread* my_thread, filc_ptr source_ptr, filc_ptr target_ptr,
                           filc_ptr fs_type_ptr, unsigned long flags, filc_ptr data_ptr)
{
    /* Remounts, bind mounts and propagation changes pass NULL source and fs_type. */
    char* source = filc_check_and_get_tmp_str_or_null(my_thread, source_ptr);
    char* target = filc_check_and_get_tmp_str(my_thread, target_ptr);
    char* fs_type = filc_check_and_get_tmp_str_or_null(my_thread, fs_type_ptr);
    char* data = filc_check_and_get_tmp_str_or_null(my_thread, data_ptr);
    return FILC_SYSCALL(my_thread, mount(source, target, fs_type, flags, data));
}

#if !PAS_GLIBC
/* musl's sys/mount.h doesn't have the mount API. */
struct mount_attr {
    uint64_t attr_set;
    uint64_t attr_clr;
    uint64_t propagation;
    uint64_t userns_fd;
};
#endif

int filc_native_zsys_mount_setattr(filc_thread* my_thread, int fd, filc_ptr path_ptr, unsigned flags,
                                   filc_ptr attr_ptr, size_t size)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(fd);
    PAS_UNUSED_PARAM(path_ptr);
    PAS_UNUSED_PARAM(flags);
    PAS_UNUSED_PARAM(attr_ptr);
    PAS_UNUSED_PARAM(size);
    filc_internal_panic(NULL, "mount_setattr not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    char* path = filc_check_and_get_tmp_str_or_null(my_thread, path_ptr);
    filc_check_read(attr_ptr, size);
#if PAS_GLIBC
    return FILC_SYSCALL(my_thread, mount_setattr(fd, path, flags,
                                                 (struct mount_attr*)filc_ptr_ptr(attr_ptr), size));
#else
    return FILC_SYSCALL(my_thread, syscall(SYS_mount_setattr, fd, path, flags,
                                           (struct mount_attr*)filc_ptr_ptr(attr_ptr), size));
#endif
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_move_mount(filc_thread* my_thread, int from_fd, filc_ptr from_path_ptr,
                                int to_fd, filc_ptr to_path_ptr, unsigned flags)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(from_fd);
    PAS_UNUSED_PARAM(from_path_ptr);
    PAS_UNUSED_PARAM(to_fd);
    PAS_UNUSED_PARAM(to_path_ptr);
    PAS_UNUSED_PARAM(flags);
    filc_internal_panic(NULL, "move_mount not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    char* from_path = filc_check_and_get_tmp_str(my_thread, from_path_ptr);
    char* to_path = filc_check_and_get_tmp_str(my_thread, to_path_ptr);
#if PAS_GLIBC
    return FILC_SYSCALL(my_thread, move_mount(from_fd, from_path, to_fd, to_path, flags));
#else
    return FILC_SYSCALL(my_thread, syscall(SYS_move_mount, from_fd, from_path, to_fd, to_path,
                                           flags));
#endif
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_open_tree(filc_thread* my_thread, int fd, filc_ptr path_ptr, unsigned flags)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(fd);
    PAS_UNUSED_PARAM(path_ptr);
    PAS_UNUSED_PARAM(flags);
    filc_internal_panic(NULL, "open_tree not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    char* path = filc_check_and_get_tmp_str(my_thread, path_ptr);
#if PAS_GLIBC
    return FILC_SYSCALL(my_thread, open_tree(fd, path, flags));
#else
    return FILC_SYSCALL(my_thread, syscall(SYS_open_tree, fd, path, flags));
#endif
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

static const size_t mnt_id_req_size_ver0 = 24;

/* The kernel refuses to copy more than PAGE_SIZE bytes of the statmount/listmount request,
   without reading any of it, so sizes above the kernel's page size get E2BIG.  Ask the OS
   what its page size is, since Fil-C also runs on kernels with pages larger than 4096 bytes
   (e.g. aarch64). */
static size_t mnt_id_req_size_max(void)
{
    return pas_real_page_size();
}

long filc_native_zsys_statmount(filc_thread* my_thread, filc_ptr req_ptr, filc_ptr buf_ptr,
                                size_t bufsize, unsigned flags)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(req_ptr);
    PAS_UNUSED_PARAM(buf_ptr);
    PAS_UNUSED_PARAM(bufsize);
    PAS_UNUSED_PARAM(flags);
    filc_internal_panic(NULL, "statmount not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    /* The kernel reads a 32-bit size from the first four bytes of the request and then copies
       that many bytes of request.  So, we have to be sure that the caller really owns that much
       memory, or the kernel would read out of bounds.  The kernel returns EINVAL for sizes less
       than MNT_ID_REQ_SIZE_VER0 and E2BIG for sizes greater than PAGE_SIZE without reading
       anything else, so we mirror those checks here. */
    size_t req_size;

    filc_check_read(req_ptr, sizeof(uint32_t));
    memcpy(&req_size, filc_ptr_ptr(req_ptr), sizeof(uint32_t));
    if (req_size < mnt_id_req_size_ver0) {
        filc_set_errno(EINVAL);
        return -1;
    }
    if (req_size > mnt_id_req_size_max()) {
        filc_set_errno(E2BIG);
        return -1;
    }
    filc_check_read(req_ptr, req_size);

    /* The kernel writes at most bufsize bytes into buf and returns EOVERFLOW if the statmount
       data does not fit, so checking write access to bufsize bytes is sufficient. */
    filc_check_write(buf_ptr, bufsize);

    /* The kernel re-reads the request's size field and then copies that many bytes of request.
       If another thread modified the request between our check and the kernel's copy, the
       kernel could read more than we validated.  So, we snapshot the request into a temporary
       buffer that only we can see, and we overwrite the snapshot's size field with the size we
       validated.  Now the kernel reads exactly req_size bytes from a req_size-byte buffer no
       matter what any other thread does. */
    void* req_copy = filc_bmalloc_allocate_tmp(my_thread, req_size);
    memcpy(req_copy, filc_ptr_ptr(req_ptr), req_size);
    *(uint32_t*)req_copy = (uint32_t)req_size;

    return FILC_SYSCALL(
        my_thread, syscall(SYS_statmount, req_copy, filc_ptr_ptr(buf_ptr), bufsize, flags));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

long filc_native_zsys_listmount(filc_thread* my_thread, filc_ptr req_ptr, filc_ptr list_ptr,
                                size_t num, unsigned flags)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(req_ptr);
    PAS_UNUSED_PARAM(list_ptr);
    PAS_UNUSED_PARAM(num);
    PAS_UNUSED_PARAM(flags);
    filc_internal_panic(NULL, "listmount not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    /* Same request validation dance as statmount. */
    size_t req_size;

    filc_check_read(req_ptr, sizeof(uint32_t));
    memcpy(&req_size, filc_ptr_ptr(req_ptr), sizeof(uint32_t));
    if (req_size < mnt_id_req_size_ver0) {
        filc_set_errno(EINVAL);
        return -1;
    }
    if (req_size > mnt_id_req_size_max()) {
        filc_set_errno(E2BIG);
        return -1;
    }
    filc_check_read(req_ptr, req_size);

    /* The kernel writes at most num mount IDs, each 8 bytes.  filc_mul_size panics if the
       multiplication would overflow. */
    filc_check_write(list_ptr, filc_mul_size(num, sizeof(uint64_t)));

    /* Same snapshot rationale as statmount, above. */
    void* req_copy = filc_bmalloc_allocate_tmp(my_thread, req_size);
    memcpy(req_copy, filc_ptr_ptr(req_ptr), req_size);
    *(uint32_t*)req_copy = (uint32_t)req_size;

    return FILC_SYSCALL(
        my_thread, syscall(SYS_listmount, req_copy, filc_ptr_ptr(list_ptr), num, flags));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_pidfd_open(filc_thread* my_thread, int pid, unsigned flags)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(pid);
    PAS_UNUSED_PARAM(flags);
    filc_internal_panic(NULL, "pidfd_open not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
#if PAS_GLIBC
    return FILC_SYSCALL(my_thread, pidfd_open(pid, flags));
#else
    return FILC_SYSCALL(my_thread, syscall(SYS_pidfd_open, pid, flags));
#endif
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_pidfd_getfd(filc_thread* my_thread, int pidfd, int targetfd, unsigned flags)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(pidfd);
    PAS_UNUSED_PARAM(targetfd);
    PAS_UNUSED_PARAM(flags);
    filc_internal_panic(NULL, "pidfd_getfd not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
#if PAS_GLIBC
    return FILC_SYSCALL(my_thread, pidfd_getfd(pidfd, targetfd, flags));
#else
    return FILC_SYSCALL(my_thread, syscall(SYS_pidfd_getfd, pidfd, targetfd, flags));
#endif
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_pivot_root(filc_thread* my_thread, filc_ptr new_root_ptr, filc_ptr put_old_ptr)
{
    char* new_root = filc_check_and_get_tmp_str(my_thread, new_root_ptr);
    char* put_old = filc_check_and_get_tmp_str(my_thread, put_old_ptr);
#if PAS_COSMO
    return FILC_SYSCALL(my_thread, pivot_root(new_root, put_old));
#else /* PAS_COSMO -> so !PAS_COSMO */
    return FILC_SYSCALL(my_thread, syscall(SYS_pivot_root, new_root, put_old));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_pidfd_send_signal(filc_thread* my_thread, int pidfd, int sig,
                                       filc_ptr siginfo_ptr, unsigned flags)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(pidfd);
    PAS_UNUSED_PARAM(sig);
    PAS_UNUSED_PARAM(siginfo_ptr);
    PAS_UNUSED_PARAM(flags);
    filc_internal_panic(NULL, "pidfd_send_signal not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    /* The kernel allows a null siginfo; in that case it delivers the signal with default siginfo
       semantics.  Note that a non-null siginfo requires CAP_SYS_ADMIN, so programs usually pass
       null. */
    if (filc_ptr_ptr(siginfo_ptr))
        filc_check_write(siginfo_ptr, sizeof(siginfo_t)); /* Maybe this could be check read? */
#if PAS_GLIBC
    return FILC_SYSCALL(my_thread, pidfd_send_signal(pidfd, sig,
                                                     (siginfo_t*)filc_ptr_ptr(siginfo_ptr), flags));
#else
    return FILC_SYSCALL(my_thread, syscall(SYS_pidfd_send_signal, pidfd, sig,
                                           (siginfo_t*)filc_ptr_ptr(siginfo_ptr), flags));
#endif
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

ssize_t filc_native_zsys_process_madvise(filc_thread* my_thread, int pidfd, filc_ptr iov_ptr,
                                         size_t n, int advice, unsigned flags)
{
#if PAS_GLIBC
    struct iovec* iov;
    if (getpid() == pidfd_getpid(pidfd) && !is_semantically_transparent_madvise_advice(advice)) {
        iov = filc_prepare_iovec(my_thread, iov_ptr, n, filc_extended_mmap_access);
        check_madvise_advice(advice);
    } else {
        FILC_CHECK(
            is_semantically_transparent_madvise_advice(advice),
            NULL,
            "process_madvise advice %d is not semantically transparent when targetting other "
            "process.", advice);
        iov = filc_prepare_iovec(my_thread, iov_ptr, n, filc_extended_no_access);
    }
    return FILC_SYSCALL(my_thread, process_madvise(pidfd, iov, n, advice, flags));
#else
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(pidfd);
    PAS_UNUSED_PARAM(iov_ptr);
    PAS_UNUSED_PARAM(n);
    PAS_UNUSED_PARAM(advice);
    PAS_UNUSED_PARAM(flags);
    filc_internal_panic(NULL, "process_madvise not supported.");
#endif
}

int filc_native_zsys_process_mrelease(filc_thread* my_thread, int pidfd, unsigned flags)
{
#if PAS_GLIBC
    return FILC_SYSCALL(my_thread, process_mrelease(pidfd, flags));
#else
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(pidfd);
    PAS_UNUSED_PARAM(flags);
    filc_internal_panic(NULL, "process_mrelease not supported.");
#endif
}

int filc_native_zsys_fanotify_init(filc_thread* my_thread, unsigned flags, unsigned event_flags)
{
#if PAS_GLIBC
    return FILC_SYSCALL(my_thread, fanotify_init(flags, event_flags));
#else
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(flags);
    PAS_UNUSED_PARAM(event_flags);
    filc_internal_panic(NULL, "fanotify_init not supported.");
#endif
}

int filc_native_zsys_fanotify_mark(filc_thread* my_thread, int fd, unsigned flags,
                                   unsigned long long mask, int dfd, filc_ptr path_ptr)
{
#if PAS_GLIBC
    char* path = filc_check_and_get_tmp_str(my_thread, path_ptr);
    return FILC_SYSCALL(my_thread, fanotify_mark(fd, flags, mask, dfd, path));
#else
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(fd);
    PAS_UNUSED_PARAM(flags);
    PAS_UNUSED_PARAM(mask);
    PAS_UNUSED_PARAM(dfd);
    PAS_UNUSED_PARAM(path_ptr);
    filc_internal_panic(NULL, "fanotify_mark not supported.");
#endif
}

int filc_native_zsys_timerfd_create(filc_thread* my_thread, int clockid, int flags)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(clockid);
    PAS_UNUSED_PARAM(flags);
    filc_internal_panic(NULL, "timerfd_create not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    return FILC_SYSCALL(my_thread, timerfd_create(clockid, flags));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_timerfd_settime(filc_thread* my_thread, int fd, int flags,
                                     filc_ptr new_value_ptr, filc_ptr old_value_ptr)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(fd);
    PAS_UNUSED_PARAM(flags);
    PAS_UNUSED_PARAM(new_value_ptr);
    PAS_UNUSED_PARAM(old_value_ptr);
    filc_internal_panic(NULL, "timerfd_settime not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    if (filc_ptr_ptr(new_value_ptr))
        filc_check_read(new_value_ptr, sizeof(struct itimerspec));
    if (filc_ptr_ptr(old_value_ptr))
        filc_check_write(old_value_ptr, sizeof(struct itimerspec));
    return FILC_SYSCALL(
        my_thread, timerfd_settime(fd, flags,
                                   (const struct itimerspec*)filc_ptr_ptr(new_value_ptr),
                                   (struct itimerspec*)filc_ptr_ptr(old_value_ptr)));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_timerfd_gettime(filc_thread* my_thread, int fd, filc_ptr curr_value_ptr)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(fd);
    PAS_UNUSED_PARAM(curr_value_ptr);
    filc_internal_panic(NULL, "timerfd_gettime not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    filc_check_write(curr_value_ptr, sizeof(struct itimerspec));
    return FILC_SYSCALL(
        my_thread, timerfd_gettime(fd, (struct itimerspec*)filc_ptr_ptr(curr_value_ptr)));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

#ifdef Q_GETNEXTQUOTA
struct nextdqblk {
    uint64_t dqb_bhardlimit;
    uint64_t dqb_bsoftlimit;
    uint64_t dqb_curspace;
    uint64_t dqb_ihardlimit;
    uint64_t dqb_isoftlimit;
    uint64_t dqb_curinodes;
    uint64_t dqb_btime;
    uint64_t dqb_itime;
    uint32_t dqb_valid;
    uint32_t dqb_id;
};
#endif

int filc_native_zsys_quotactl(filc_thread* my_thread, int cmd, filc_ptr special_ptr, int id,
                              filc_ptr addr_ptr)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(cmd);
    PAS_UNUSED_PARAM(special_ptr);
    PAS_UNUSED_PARAM(id);
    PAS_UNUSED_PARAM(addr_ptr);
    filc_internal_panic(NULL, "quotactl not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    char* special = filc_check_and_get_tmp_str_or_null(my_thread, special_ptr);
    char* addr = NULL;
    switch (cmd >> SUBCMDSHIFT) {
    case Q_QUOTAON:
        addr = filc_check_and_get_tmp_str_or_null(my_thread, addr_ptr);
        break;
    case Q_QUOTAOFF:
    case Q_SYNC:
        break;
    case Q_GETQUOTA:
        filc_check_write(addr_ptr, sizeof(struct dqblk));
        addr = (char*)filc_ptr_ptr(addr_ptr);
        break;
#ifdef Q_GETNEXTQUOTA
    case Q_GETNEXTQUOTA:
        filc_check_write(addr_ptr, sizeof(struct nextdqblk));
        addr = (char*)filc_ptr_ptr(addr_ptr);
        break;
#endif
    case Q_SETQUOTA:
        filc_check_read(addr_ptr, sizeof(struct dqblk));
        addr = (char*)filc_ptr_ptr(addr_ptr);
        break;
    case Q_GETINFO:
        filc_check_write(addr_ptr, sizeof(struct dqinfo));
        addr = (char*)filc_ptr_ptr(addr_ptr);
        break;
    case Q_SETINFO:
        filc_check_read(addr_ptr, sizeof(struct dqinfo));
        addr = (char*)filc_ptr_ptr(addr_ptr);
        break;
    case Q_GETFMT:
        filc_check_write(addr_ptr, 4);
        addr = (char*)filc_ptr_ptr(addr_ptr);
        break;
#ifdef Q_GETSTATS
    case Q_GETSTATS:
        filc_check_write(addr_ptr, sizeof(struct dqstats));
        addr = (char*)filc_ptr_ptr(addr_ptr);
        break;
#endif
    default:
        filc_safety_panic(NULL, "unrecognized quotactl command %d.", cmd);
    }
    return FILC_SYSCALL(my_thread, quotactl(cmd, special, id, addr));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_unshare(filc_thread* my_thread, int flags)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(flags);
    filc_internal_panic(NULL, "unshare not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    return FILC_SYSCALL(my_thread, unshare(flags));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

#if !PAS_COSMO
/* Only used by the name_to_handle_at/open_by_handle_at forwarders, which
   panic under cosmo. */
static struct file_handle* check_and_get_file_handle(filc_ptr handle_ptr)
{
    filc_check_write(handle_ptr, PAS_OFFSETOF(struct file_handle, f_handle));
    struct file_handle* handle = (struct file_handle*)filc_ptr_ptr(handle_ptr);
    filc_check_write(handle_ptr,
                     filc_add_size(
                         PAS_OFFSETOF(struct file_handle, f_handle),
                         (size_t)handle->handle_bytes));
    return handle;
}
#endif /* !PAS_COSMO */

int filc_native_zsys_name_to_handle_at(filc_thread* my_thread, int fd, filc_ptr path_ptr,
                                       filc_ptr handle_ptr, filc_ptr mount_id_ptr, int flags)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(fd);
    PAS_UNUSED_PARAM(path_ptr);
    PAS_UNUSED_PARAM(handle_ptr);
    PAS_UNUSED_PARAM(mount_id_ptr);
    PAS_UNUSED_PARAM(flags);
    filc_internal_panic(NULL, "name_to_handle_at not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    char* path = filc_check_and_get_tmp_str(my_thread, path_ptr);
    struct file_handle* handle = check_and_get_file_handle(handle_ptr);
    filc_check_write(mount_id_ptr, sizeof(int));
    return FILC_SYSCALL(my_thread, name_to_handle_at(fd, path, handle,
                                                     (int*)filc_ptr_ptr(mount_id_ptr), flags));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_open_by_handle_at(filc_thread* my_thread, int mount_fd, filc_ptr handle_ptr,
                                       int flags)

{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(mount_fd);
    PAS_UNUSED_PARAM(handle_ptr);
    PAS_UNUSED_PARAM(flags);
    filc_internal_panic(NULL, "open_by_handle_at not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    struct file_handle* handle = check_and_get_file_handle(handle_ptr);
    return FILC_SYSCALL(my_thread, open_by_handle_at(mount_fd, handle, flags));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_pkey_alloc(filc_thread* my_thread, unsigned flags, unsigned rights)
{
#if PAS_GLIBC
    return FILC_SYSCALL(my_thread, pkey_alloc(flags, rights));
#else
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(flags);
    PAS_UNUSED_PARAM(rights);
    filc_internal_panic(NULL, "pkey_alloc not supported.");
#endif
}

int filc_native_zsys_pkey_free(filc_thread* my_thread, int pkey)
{
#if PAS_GLIBC
    return FILC_SYSCALL(my_thread, pkey_free(pkey));
#else
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(pkey);
    filc_internal_panic(NULL, "pkey_free not supported.");
#endif
}

int filc_native_zsys_memfd_create(filc_thread* my_thread, filc_ptr name_ptr, unsigned flags)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(name_ptr);
    PAS_UNUSED_PARAM(flags);
    filc_internal_panic(NULL, "memfd_create not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    char* name = filc_check_and_get_tmp_str(my_thread, name_ptr);
    return FILC_SYSCALL(my_thread, memfd_create(name, flags));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_setns(filc_thread* my_thread, int fd, int nstype)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(fd);
    PAS_UNUSED_PARAM(nstype);
    filc_internal_panic(NULL, "setns not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    return FILC_SYSCALL(my_thread, setns(fd, nstype));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_sigqueue(filc_thread* my_thread, int pid, int sig, filc_ptr value_ptr)
{
    if (is_unsafe_signal_for_kill(sig)) {
        filc_set_errno(ENOSYS);
        return -1;
    }
    union sigval sigval;
    sigval.sival_ptr = filc_ptr_ptr(value_ptr);
    return FILC_SYSCALL(my_thread, sigqueue(pid, sig, sigval));
}

int filc_native_zsys_openat(filc_thread* my_thread, int dirfd, filc_ptr path_ptr, int flags,
                            filc_cc_cursor* args)
{
    static const bool verbose = false;
    unsigned mode = 0;
    if (filc_cc_cursor_has_next(args, FILC_WORD_SIZE))
        mode = filc_cc_cursor_get_next_unsigned(my_thread, args);
    char* path = filc_check_and_get_tmp_str(my_thread, path_ptr);
    if (verbose)
        pas_log("doing an openat with dirfd = %d, path = %s, flags = %d.\n", dirfd, path, flags);
    return FILC_SYSCALL(my_thread, openat(dirfd, path, flags, mode));
}

struct known_open_how {
    uint64_t flags;
    uint64_t mode;
    uint64_t resolve;
};

int filc_native_zsys_openat2(filc_thread* my_thread, int dirfd, filc_ptr path_ptr, filc_ptr how_ptr,
                             size_t size)
{
    static const bool verbose = false;
    char* path = filc_check_and_get_tmp_str(my_thread, path_ptr);
    filc_check_read(how_ptr, size);

    /* These shenanigans are necessary in case future kernel versions at a pointer field to
       open_how. */
    size_t actual_size = size;
    if (size > sizeof(struct known_open_how)) {
        char* bytes = (char*)filc_ptr_ptr(how_ptr);
        for (size_t i = sizeof(struct known_open_how); i < size; i++) {
            if (bytes[i]) {
                filc_set_errno(E2BIG);
                return -1;
            }
        }
        actual_size = sizeof(struct known_open_how);
    }

    if (verbose) {
        pas_log("doing an openat2 with dirfd = %d, path = %s, size = %zu.\n",
                dirfd, path, actual_size);
    }

#if PAS_COSMO
    /* Cosmo doesn't expose openat2(2).  The capability checks above still run,
       so that bad arguments get the same safety errors as on musl/glibc; only
       the actual syscall is unavailable. */
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(dirfd);
    filc_internal_panic(NULL, "openat2 not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    return FILC_SYSCALL(
        my_thread, syscall(SYS_openat2, dirfd, path, filc_ptr_ptr(how_ptr), actual_size));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_statfs(filc_thread* my_thread, filc_ptr path_ptr, filc_ptr buf_ptr)
{
    char* path = filc_check_and_get_tmp_str(my_thread, path_ptr);
    filc_check_write(buf_ptr, sizeof(struct statfs));
    return FILC_SYSCALL(my_thread, statfs(path, (struct statfs*)filc_ptr_ptr(buf_ptr)));
}

int filc_native_zsys_fstatfs(filc_thread* my_thread, int fd, filc_ptr buf_ptr)
{
    filc_check_write(buf_ptr, sizeof(struct statfs));
    return FILC_SYSCALL(my_thread, fstatfs(fd, (struct statfs*)filc_ptr_ptr(buf_ptr)));
}

int filc_native_zsys_statvfs(filc_thread* my_thread, filc_ptr path_ptr, filc_ptr buf_ptr)
{
    char* path = filc_check_and_get_tmp_str(my_thread, path_ptr);
    filc_check_write(buf_ptr, sizeof(struct statvfs));
    return FILC_SYSCALL(my_thread, statvfs(path, (struct statvfs*)filc_ptr_ptr(buf_ptr)));
}

int filc_native_zsys_fstatvfs(filc_thread* my_thread, int fd, filc_ptr buf_ptr)
{
    filc_check_write(buf_ptr, sizeof(struct statvfs));
    return FILC_SYSCALL(my_thread, fstatvfs(fd, (struct statvfs*)filc_ptr_ptr(buf_ptr)));
}

int filc_native_zsys_renameat(filc_thread* my_thread, int oldfd, filc_ptr old_ptr, int newfd,
                              filc_ptr new_ptr)
{
    char* old = filc_check_and_get_tmp_str(my_thread, old_ptr);
    char* new_path = filc_check_and_get_tmp_str(my_thread, new_ptr);
    return FILC_SYSCALL(my_thread, renameat(oldfd, old, newfd, new_path));
}

int filc_native_zsys_getcpu(filc_thread* my_thread, filc_ptr cpu_ptr, filc_ptr node_ptr)
{
#if PAS_GLIBC || PAS_COSMO
    if (filc_ptr_ptr(cpu_ptr))
        filc_check_write(cpu_ptr, sizeof(unsigned));
    if (filc_ptr_ptr(node_ptr))
        filc_check_write(node_ptr, sizeof(unsigned));
    return FILC_SYSCALL(my_thread, getcpu((unsigned*)filc_ptr_ptr(cpu_ptr),
                                          (unsigned*)filc_ptr_ptr(node_ptr)));
#else /* PAS_GLIBC || PAS_COSMO -> so !PAS_GLIBC && !PAS_COSMO */
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(cpu_ptr);
    PAS_UNUSED_PARAM(node_ptr);
    filc_internal_panic(NULL, "getcpu not supported.");
    return -1;
#endif /* PAS_GLIBC || PAS_COSMO -> so end of !PAS_GLIBC && !PAS_COSMO */
}

int filc_native_zsys_sched_getcpu(filc_thread* my_thread)
{
    return FILC_SYSCALL(my_thread, sched_getcpu());
}

int filc_native_zsys_msync(filc_thread* my_thread, filc_ptr start_ptr, size_t len, int flags)
{
    /* msync() doesn't change anything in *our* memory. Hence, it's always safe. At worst the kernel
       will reject it because the pointer doesn't point to something that msync() makes sense for. */
    return FILC_SYSCALL(my_thread, msync(filc_ptr_ptr(start_ptr), len, flags));
}

int filc_native_zsys_waitid(filc_thread* my_thread, int idtype, unsigned id, filc_ptr info_ptr,
                            int options)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(idtype);
    PAS_UNUSED_PARAM(id);
    PAS_UNUSED_PARAM(info_ptr);
    PAS_UNUSED_PARAM(options);
    filc_internal_panic(NULL, "waitid not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    if (filc_ptr_ptr(info_ptr))
        filc_check_write(info_ptr, sizeof(siginfo_t));
    return FILC_SYSCALL(my_thread, waitid((idtype_t)idtype, id, (siginfo_t*)filc_ptr_ptr(info_ptr), options));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_sigtimedwait(filc_thread* my_thread, filc_ptr set_ptr, filc_ptr info_ptr,
                                  filc_ptr timeout_ptr)
{
    filc_check_user_sigset(set_ptr, filc_read_access);
    sigset_t sigmask;
    filc_from_user_sigset((sigset_t*)filc_ptr_ptr(set_ptr), &sigmask);
    if (filc_ptr_ptr(info_ptr))
        filc_check_write(info_ptr, sizeof(siginfo_t));
    if (filc_ptr_ptr(timeout_ptr))
        filc_check_read(timeout_ptr, sizeof(struct timespec));
    return FILC_SYSCALL(my_thread, sigtimedwait(&sigmask, (siginfo_t*)filc_ptr_ptr(info_ptr),
                                                (const struct timespec*)filc_ptr_ptr(timeout_ptr)));
}

int filc_native_zsys_fdatasync(filc_thread* my_thread, int fd)
{
    return FILC_SYSCALL(my_thread, fdatasync(fd));
}

ssize_t filc_native_zsys_copy_file_range(filc_thread* my_thread, int fd_in, filc_ptr off_in_ptr,
                                         int fd_out, filc_ptr off_out_ptr, size_t len, unsigned flags)
{
    if (filc_ptr_ptr(off_in_ptr))
        filc_check_write(off_in_ptr, sizeof(loff_t));
    if (filc_ptr_ptr(off_out_ptr))
        filc_check_write(off_out_ptr, sizeof(loff_t));
    return FILC_SYSCALL(my_thread, copy_file_range(fd_in, (loff_t*)filc_ptr_ptr(off_in_ptr),
                                                   fd_out, (loff_t*)filc_ptr_ptr(off_out_ptr),
                                                   len, flags));
}

int filc_native_zsys_renameat2(filc_thread* my_thread, int oldfd, filc_ptr old_ptr, int newfd,
                               filc_ptr new_ptr, unsigned flags)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(oldfd);
    PAS_UNUSED_PARAM(old_ptr);
    PAS_UNUSED_PARAM(newfd);
    PAS_UNUSED_PARAM(new_ptr);
    PAS_UNUSED_PARAM(flags);
    filc_internal_panic(NULL, "renameat2 not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    char* old = filc_check_and_get_tmp_str(my_thread, old_ptr);
    char* new_path = filc_check_and_get_tmp_str(my_thread, new_ptr);
#if PAS_GLIBC
    return FILC_SYSCALL(my_thread, renameat2(oldfd, old, newfd, new_path, flags));
#else
    return FILC_SYSCALL(my_thread, syscall(SYS_renameat2, oldfd, old, newfd, new_path, flags));
#endif
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

#if !PAS_GLIBC
struct statx {
    uint32_t stx_mask;
    uint32_t stx_blksize;
    uint64_t stx_attributes;
    uint32_t stx_nlink;
    uint32_t stx_uid;
    uint32_t stx_gid;
    uint16_t stx_mode;
    uint16_t pad1;
    uint64_t stx_ino;
    uint64_t stx_size;
    uint64_t stx_blocks;
    uint64_t stx_attributes_mask;
    struct {
        int64_t tv_sec;
        uint32_t tv_nsec;
        int32_t pad;
    } stx_atime, stx_btime, stx_ctime, stx_mtime;
    uint32_t stx_rdev_major;
    uint32_t stx_rdev_minor;
    uint32_t stx_dev_major;
    uint32_t stx_dev_minor;
    uint64_t spare[14];
};
#endif

int filc_native_zsys_statx(filc_thread* my_thread, int dirfd, filc_ptr pathname_ptr, int flags,
                           unsigned mask, filc_ptr statxbuf_ptr)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(dirfd);
    PAS_UNUSED_PARAM(pathname_ptr);
    PAS_UNUSED_PARAM(flags);
    PAS_UNUSED_PARAM(mask);
    PAS_UNUSED_PARAM(statxbuf_ptr);
    filc_internal_panic(NULL, "statx not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    char* pathname = filc_check_and_get_tmp_str(my_thread, pathname_ptr);
    filc_check_write(statxbuf_ptr, sizeof(struct statx));
#if PAS_GLIBC
    return FILC_SYSCALL(
        my_thread, statx(dirfd, pathname, flags, mask, (struct statx*)filc_ptr_ptr(statxbuf_ptr)));
#else
    return FILC_SYSCALL(
        my_thread, syscall(SYS_statx, dirfd, pathname, flags, mask,
                           (struct statx*)filc_ptr_ptr(statxbuf_ptr)));
#endif
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

ssize_t filc_native_zsys_splice(filc_thread* my_thread, int fd_in, filc_ptr off_in_ptr, int fd_out,
                                filc_ptr off_out_ptr, size_t len, unsigned flags)
{
    if (filc_ptr_ptr(off_in_ptr))
        filc_check_write(off_in_ptr, sizeof(loff_t));
    if (filc_ptr_ptr(off_out_ptr))
        filc_check_write(off_out_ptr, sizeof(loff_t));
    return FILC_SYSCALL(my_thread, splice(fd_in, (loff_t*)filc_ptr_ptr(off_in_ptr), fd_out,
                                          (loff_t*)filc_ptr_ptr(off_out_ptr), len, flags));
}

ssize_t filc_native_zsys_tee(filc_thread* my_thread, int fd_in, int fd_out, size_t len,
                             unsigned flags)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(fd_in);
    PAS_UNUSED_PARAM(fd_out);
    PAS_UNUSED_PARAM(len);
    PAS_UNUSED_PARAM(flags);
    filc_internal_panic(NULL, "tee not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    return FILC_SYSCALL(my_thread, tee(fd_in, fd_out, len, flags));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

ssize_t filc_native_zsys_vmsplice(filc_thread* my_thread, int fd, filc_ptr user_iov, size_t cnt,
                                  unsigned flags)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(fd);
    PAS_UNUSED_PARAM(user_iov);
    PAS_UNUSED_PARAM(cnt);
    PAS_UNUSED_PARAM(flags);
    filc_internal_panic(NULL, "vmsplice not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    check_fd(fd);
    ssize_t result;
    /* vmsplice either transfers user memory into a pipe, or pipe data into user memory.  The
       kernel picks the direction based on the fd's file mode: if the fd is writable then the
       kernel reads the iovec buffers (vmsplice_to_pipe); if the fd is read-only then the kernel
       writes the iovec buffers (vmsplice_to_user).  If the fd is not a pipe then the syscall
       fails with EINVAL before any user memory is touched.  So, check the iovec buffers for the
       kind of access that the kernel will actually perform. */
    filc_extended_access_kind kind = filc_extended_no_access;
    struct stat st;
    filc_exit(my_thread);
    if (!fstat(fd, &st) && S_ISFIFO(st.st_mode)) {
        int accmode = fcntl(fd, F_GETFL) & O_ACCMODE;
        kind = accmode == O_RDONLY ? filc_extended_write_access : filc_extended_read_access;
    }
    filc_enter(my_thread);
    struct iovec* iov = filc_prepare_iovec(my_thread, user_iov, cnt, kind);
    filc_exit(my_thread);
    result = vmsplice(fd, iov, cnt, flags);
    int my_errno = errno;
    filc_enter(my_thread);
    if (result < 0)
        filc_set_errno(my_errno);
    return result;
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_mknod(filc_thread* my_thread, filc_ptr pathname_ptr, unsigned mode,
                           unsigned long dev)
{
    char* pathname = filc_check_and_get_tmp_str(my_thread, pathname_ptr);
    return FILC_SYSCALL(my_thread, mknod(pathname, mode, dev));
}

int filc_native_zsys_mknodat(filc_thread* my_thread, int dirfd, filc_ptr pathname_ptr, unsigned mode,
                             unsigned long dev)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(dirfd);
    PAS_UNUSED_PARAM(pathname_ptr);
    PAS_UNUSED_PARAM(mode);
    PAS_UNUSED_PARAM(dev);
    filc_internal_panic(NULL, "mknodat not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    char* pathname = filc_check_and_get_tmp_str(my_thread, pathname_ptr);
    return FILC_SYSCALL(my_thread, mknodat(dirfd, pathname, mode, dev));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_reboot(filc_thread* my_thread, int howto)
{
    return FILC_SYSCALL(my_thread, reboot(howto));
}

int filc_native_zsys_umount2(filc_thread* my_thread, filc_ptr special_ptr, int flags)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(special_ptr);
    PAS_UNUSED_PARAM(flags);
    filc_internal_panic(NULL, "umount2 not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    char* special = filc_check_and_get_tmp_str(my_thread, special_ptr);
    return FILC_SYSCALL(my_thread, umount2(special, flags));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

struct ksigevent {
    union sigval sigev_value;
    int sigev_signo;
    int sigev_notify;
    int sigev_tid;
};

int filc_native_zsys_timer_create(filc_thread* my_thread, int clockid, filc_ptr ksev_ptr,
                                  filc_ptr timer_ptr)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(clockid);
    PAS_UNUSED_PARAM(ksev_ptr);
    PAS_UNUSED_PARAM(timer_ptr);
    filc_internal_panic(NULL, "timer_create not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    /* POSIX allows a null ksevp; in that case the kernel creates a timer that delivers SIGALRM
       with default semantics. */
    if (filc_ptr_ptr(ksev_ptr))
        filc_check_write(ksev_ptr, sizeof(struct ksigevent)); /* Maybe this could be check read? */
    filc_check_write(timer_ptr, sizeof(int));
    return FILC_SYSCALL(my_thread, syscall(SYS_timer_create, clockid,
                                           (struct ksigevent*)filc_ptr_ptr(ksev_ptr),
                                           (int*)filc_ptr_ptr(timer_ptr)));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_timer_getoverrun(filc_thread* my_thread, int timer)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(timer);
    filc_internal_panic(NULL, "timer_getoverrun not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    return FILC_SYSCALL(my_thread, syscall(SYS_timer_getoverrun, timer));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_timer_settime(filc_thread* my_thread, int timer, int flags, filc_ptr val_ptr,
                                   filc_ptr old_ptr)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(timer);
    PAS_UNUSED_PARAM(flags);
    PAS_UNUSED_PARAM(val_ptr);
    PAS_UNUSED_PARAM(old_ptr);
    filc_internal_panic(NULL, "timer_settime not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    if (filc_ptr_ptr(val_ptr))
        filc_check_read(val_ptr, sizeof(struct itimerspec));
    if (filc_ptr_ptr(old_ptr))
        filc_check_write(old_ptr, sizeof(struct itimerspec));
    return FILC_SYSCALL(my_thread, syscall(SYS_timer_settime, timer, flags,
                                           (const struct itimerspec*)filc_ptr_ptr(val_ptr),
                                           (struct itimerspec*)filc_ptr_ptr(old_ptr)));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_timer_delete(filc_thread* my_thread, int timer)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(timer);
    filc_internal_panic(NULL, "timer_delete not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    return FILC_SYSCALL(my_thread, syscall(SYS_timer_delete, timer));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_timer_gettime(filc_thread* my_thread, int timer, filc_ptr val_ptr)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(timer);
    PAS_UNUSED_PARAM(val_ptr);
    filc_internal_panic(NULL, "timer_gettime not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    if (filc_ptr_ptr(val_ptr))
        filc_check_write(val_ptr, sizeof(struct itimerspec));
    return FILC_SYSCALL(my_thread, syscall(SYS_timer_gettime, timer,
                                           (struct itimerspec*)filc_ptr_ptr(val_ptr)));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_fallocate(filc_thread* my_thread, int fd, int mode, long offset, long len)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(fd);
    PAS_UNUSED_PARAM(mode);
    PAS_UNUSED_PARAM(offset);
    PAS_UNUSED_PARAM(len);
    filc_internal_panic(NULL, "fallocate not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    return FILC_SYSCALL(my_thread, fallocate(fd, mode, offset, len));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

long filc_native_zsys_keyctl(filc_thread* my_thread, int op, filc_cc_cursor* args)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(op);
    PAS_UNUSED_PARAM(args);
    filc_internal_panic(NULL, "keyctl not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    switch (op) {
    case KEYCTL_GET_KEYRING_ID:
    case KEYCTL_LINK:
    case KEYCTL_SETPERM:
    case KEYCTL_UNLINK:
    case KEYCTL_SET_TIMEOUT:
    case KEYCTL_GET_PERSISTENT: {
        int arg1 = filc_cc_cursor_get_next_int(my_thread, args);
        int arg2 = filc_cc_cursor_get_next_int(my_thread, args);
        return FILC_SYSCALL(my_thread, syscall(SYS_keyctl, op, arg1, arg2));
    }

    case KEYCTL_JOIN_SESSION_KEYRING: {
        filc_ptr desc_ptr = filc_cc_cursor_get_next_ptr(my_thread, args);
        char* desc = filc_check_and_get_tmp_str_or_null(my_thread, desc_ptr);
        return FILC_SYSCALL(my_thread, syscall(SYS_keyctl, KEYCTL_JOIN_SESSION_KEYRING, desc));
    }

    case KEYCTL_REVOKE:
    case KEYCTL_CLEAR:
    case KEYCTL_SET_REQKEY_KEYRING:
    case KEYCTL_ASSUME_AUTHORITY:
    case KEYCTL_INVALIDATE: {
        int arg = filc_cc_cursor_get_next_int(my_thread, args);
        return FILC_SYSCALL(my_thread, syscall(SYS_keyctl, op, arg));
    }

    case KEYCTL_UPDATE: {
        int id = filc_cc_cursor_get_next_int(my_thread, args);
        filc_ptr payload_ptr = filc_cc_cursor_get_next_ptr(my_thread, args);
        size_t plen = filc_cc_cursor_get_next_size_t(my_thread, args);
        filc_check_read(payload_ptr, plen);
        return FILC_SYSCALL(my_thread, syscall(SYS_keyctl, KEYCTL_UPDATE, id,
                                               filc_ptr_ptr(payload_ptr), plen));
    }

    case KEYCTL_CHOWN:
    case KEYCTL_NEGATE: {
        int arg1 = filc_cc_cursor_get_next_int(my_thread, args);
        int arg2 = filc_cc_cursor_get_next_int(my_thread, args);
        int arg3 = filc_cc_cursor_get_next_int(my_thread, args);
        return FILC_SYSCALL(my_thread, syscall(SYS_keyctl, op, arg1, arg2, arg3));
    }

    case KEYCTL_DESCRIBE:
    case KEYCTL_READ:
    case KEYCTL_GET_SECURITY: {
        int id = filc_cc_cursor_get_next_int(my_thread, args);
        filc_ptr buffer = filc_cc_cursor_get_next_ptr(my_thread, args);
        size_t buflen = filc_cc_cursor_get_next_size_t(my_thread, args);
        filc_check_write(buffer, buflen);
        return FILC_SYSCALL(my_thread, syscall(SYS_keyctl, op, id, filc_ptr_ptr(buffer), buflen));
    }

    case KEYCTL_SEARCH: {
        int ringid = filc_cc_cursor_get_next_int(my_thread, args);
        filc_ptr type_ptr = filc_cc_cursor_get_next_ptr(my_thread, args);
        filc_ptr description_ptr = filc_cc_cursor_get_next_ptr(my_thread, args);
        int destringid = filc_cc_cursor_get_next_int(my_thread, args);
        char* type = filc_check_and_get_tmp_str(my_thread, type_ptr);
        char* description = filc_check_and_get_tmp_str(my_thread, description_ptr);
        return FILC_SYSCALL(my_thread, syscall(SYS_keyctl, KEYCTL_SEARCH, ringid, type, description,
                                               destringid));
    }

    case KEYCTL_INSTANTIATE: {
        int id = filc_cc_cursor_get_next_int(my_thread, args);
        filc_ptr payload_ptr = filc_cc_cursor_get_next_ptr(my_thread, args);
        size_t plen = filc_cc_cursor_get_next_size_t(my_thread, args);
        int ringid = filc_cc_cursor_get_next_int(my_thread, args);
        filc_check_read(payload_ptr, plen);
        return FILC_SYSCALL(my_thread, syscall(SYS_keyctl, KEYCTL_INSTANTIATE, id,
                                               filc_ptr_ptr(payload_ptr), plen, ringid));
    }

    case KEYCTL_SESSION_TO_PARENT:
        return FILC_SYSCALL(my_thread, syscall(SYS_keyctl, op));

    case KEYCTL_REJECT:
    case KEYCTL_MOVE: {
        int arg1 = filc_cc_cursor_get_next_int(my_thread, args);
        int arg2 = filc_cc_cursor_get_next_int(my_thread, args);
        int arg3 = filc_cc_cursor_get_next_int(my_thread, args);
        int arg4 = filc_cc_cursor_get_next_int(my_thread, args);
        return FILC_SYSCALL(my_thread, syscall(SYS_keyctl, op, arg1, arg2, arg3, arg4));
    }

    case KEYCTL_INSTANTIATE_IOV: {
        int id = filc_cc_cursor_get_next_int(my_thread, args);
        filc_ptr payload_iov_ptr = filc_cc_cursor_get_next_ptr(my_thread, args);
        unsigned ioc = filc_cc_cursor_get_next_unsigned(my_thread, args);
        int ringid = filc_cc_cursor_get_next_int(my_thread, args);
        struct iovec* iov = filc_prepare_iovec(my_thread, payload_iov_ptr, ioc,
                                               filc_extended_read_access);
        return FILC_SYSCALL(my_thread, syscall(SYS_keyctl, KEYCTL_INSTANTIATE_IOV, id, iov, ioc,
                                               ringid));
    }

    case KEYCTL_DH_COMPUTE:
        filc_safety_panic(NULL, "invalid direct use of keyctl(KEYCTL_DH_COMPUTE); use "
                          "keyctl_dh_compute or keyctl_dh_compute_kdf instead.");

    case KEYCTL_RESTRICT_KEYRING: {
        int keyring = filc_cc_cursor_get_next_int(my_thread, args);
        filc_ptr type_ptr = filc_cc_cursor_get_next_ptr(my_thread, args);
        filc_ptr restriction_ptr = filc_cc_cursor_get_next_ptr(my_thread, args);
        char* type = filc_check_and_get_tmp_str_or_null(my_thread, type_ptr);
        char* restriction = filc_check_and_get_tmp_str_or_null(my_thread, restriction_ptr);
        return FILC_SYSCALL(my_thread, syscall(SYS_keyctl, KEYCTL_RESTRICT_KEYRING, keyring, type,
                                               restriction));
    }

    case KEYCTL_PKEY_QUERY:
        filc_safety_panic(NULL, "invalid direct use of keyctl(KEYCTL_PKEY_QUERY); use "
                          "keyctl_pkey_query instead.");

    case KEYCTL_PKEY_ENCRYPT:
        filc_safety_panic(NULL, "invalid direct use of keyctl(KEYCTL_PKEY_ENCRYPT); use "
                          "keyctl_pkey_encrypt instead.");

    case KEYCTL_PKEY_DECRYPT:
        filc_safety_panic(NULL, "invalid direct use of keyctl(KEYCTL_PKEY_DECRYPT); use "
                          "keyctl_pkey_decrypt instead.");

    case KEYCTL_PKEY_SIGN:
        filc_safety_panic(NULL, "invalid direct use of keyctl(KEYCTL_PKEY_SIGN); use "
                          "keyctl_pkey_sigh instead.");

    case KEYCTL_PKEY_VERIFY:
        filc_safety_panic(NULL, "invalid direct use of keyctl(KEYCTL_PKEY_VERIFY); use "
                          "keyctl_pkey_verify instead.");

    default:
        filc_set_errno(ENOSYS);
        return -1;
    }
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_add_key(filc_thread* my_thread, filc_ptr type_ptr, filc_ptr description_ptr,
                             filc_ptr payload_ptr, size_t plen, int ringid)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(type_ptr);
    PAS_UNUSED_PARAM(description_ptr);
    PAS_UNUSED_PARAM(payload_ptr);
    PAS_UNUSED_PARAM(plen);
    PAS_UNUSED_PARAM(ringid);
    filc_internal_panic(NULL, "add_key not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    char* type = filc_check_and_get_tmp_str(my_thread, type_ptr);
    char* description = filc_check_and_get_tmp_str(my_thread, description_ptr);
    filc_check_read(payload_ptr, plen);
    return FILC_SYSCALL(my_thread, syscall(SYS_add_key, type, description, filc_ptr_ptr(payload_ptr),
                                           plen, ringid));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_request_key(filc_thread* my_thread, filc_ptr type_ptr, filc_ptr description_ptr,
                                 filc_ptr callout_ptr, int destringid)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(type_ptr);
    PAS_UNUSED_PARAM(description_ptr);
    PAS_UNUSED_PARAM(callout_ptr);
    PAS_UNUSED_PARAM(destringid);
    filc_internal_panic(NULL, "request_key not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    char* type = filc_check_and_get_tmp_str(my_thread, type_ptr);
    char* description = filc_check_and_get_tmp_str(my_thread, description_ptr);
    char* callout = filc_check_and_get_tmp_str_or_null(my_thread, callout_ptr);
    return FILC_SYSCALL(my_thread, syscall(SYS_request_key, type, description, callout, destringid));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

long filc_native_zsys_keyctl_dh_compute(filc_thread* my_thread, int priv, int prime, int base,
                                        filc_ptr buffer_ptr, size_t buflen)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(priv);
    PAS_UNUSED_PARAM(prime);
    PAS_UNUSED_PARAM(base);
    PAS_UNUSED_PARAM(buffer_ptr);
    PAS_UNUSED_PARAM(buflen);
    filc_internal_panic(NULL, "keyctl_dh_compute not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    filc_check_write(buffer_ptr, buflen);
    
    struct keyctl_dh_params params;
    pas_zero_memory(&params, sizeof(params));
    params.priv = priv;
    params.prime = prime;
    params.base = base;

    return FILC_SYSCALL(my_thread, syscall(SYS_keyctl, KEYCTL_DH_COMPUTE, &params,
                                           filc_ptr_ptr(buffer_ptr), buflen, NULL));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

long filc_native_zsys_keyctl_dh_compute_kdf(filc_thread* my_thread, int priv, int prime, int base,
                                            filc_ptr hashname_ptr, filc_ptr otherinfo_ptr,
                                            size_t otherinfolen, filc_ptr buffer_ptr, size_t buflen)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(priv);
    PAS_UNUSED_PARAM(prime);
    PAS_UNUSED_PARAM(base);
    PAS_UNUSED_PARAM(hashname_ptr);
    PAS_UNUSED_PARAM(otherinfo_ptr);
    PAS_UNUSED_PARAM(otherinfolen);
    PAS_UNUSED_PARAM(buffer_ptr);
    PAS_UNUSED_PARAM(buflen);
    filc_internal_panic(NULL, "keyctl_dh_compute_kdf not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    char* hashname = filc_check_and_get_tmp_str(my_thread, hashname_ptr);
    filc_check_write(otherinfo_ptr, otherinfolen); /* Maybe this is readonly? Let's play it safe
                                                      though. */
    filc_check_write(buffer_ptr, buflen);
    
    struct keyctl_dh_params params;
    pas_zero_memory(&params, sizeof(params));
    params.priv = priv;
    params.prime = prime;
    params.base = base;

    struct keyctl_kdf_params kdfparams;
    pas_zero_memory(&kdfparams, sizeof(kdfparams));
    kdfparams.hashname = (char*)filc_ptr_ptr(hashname_ptr);
    kdfparams.otherinfo = (char*)filc_ptr_ptr(otherinfo_ptr);
    kdfparams.otherinfolen = otherinfolen;

    return FILC_SYSCALL(my_thread, syscall(SYS_keyctl, KEYCTL_DH_COMPUTE, &params,
                                           filc_ptr_ptr(buffer_ptr), buflen, &kdfparams));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

long filc_native_zsys_keyctl_pkey_query(filc_thread* my_thread, int key_id, filc_ptr info_ptr,
                                        filc_ptr result_ptr)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(key_id);
    PAS_UNUSED_PARAM(info_ptr);
    PAS_UNUSED_PARAM(result_ptr);
    filc_internal_panic(NULL, "keyctl_pkey_query not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    char* info = filc_check_and_get_tmp_str_or_null(my_thread, info_ptr);
    if (filc_ptr_ptr(result_ptr))
        filc_check_write(result_ptr, sizeof(struct keyctl_pkey_query));
    return FILC_SYSCALL(my_thread, syscall(SYS_keyctl, KEYCTL_PKEY_QUERY, key_id, NULL, info,
                                           filc_ptr_ptr(result_ptr)));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

long filc_native_zsys_keyctl_pkey_encrypt(filc_thread* my_thread, int key_id, filc_ptr info_ptr,
                                          filc_ptr data_ptr, size_t data_len, filc_ptr enc_ptr,
                                          size_t enc_len)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(key_id);
    PAS_UNUSED_PARAM(info_ptr);
    PAS_UNUSED_PARAM(data_ptr);
    PAS_UNUSED_PARAM(data_len);
    PAS_UNUSED_PARAM(enc_ptr);
    PAS_UNUSED_PARAM(enc_len);
    filc_internal_panic(NULL, "keyctl_pkey_encrypt not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    char* info = filc_check_and_get_tmp_str_or_null(my_thread, info_ptr);
    filc_check_read(data_ptr, data_len);
    filc_check_write(enc_ptr, enc_len);

    struct keyctl_pkey_params params;
    pas_zero_memory(&params, sizeof(params));
    params.key_id = key_id;
    params.in_len = data_len;
    params.out_len = enc_len;

    return FILC_SYSCALL(my_thread, syscall(SYS_keyctl, KEYCTL_PKEY_ENCRYPT, &params, info,
                                           filc_ptr_ptr(data_ptr), filc_ptr_ptr(enc_ptr)));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

long filc_native_zsys_keyctl_pkey_decrypt(filc_thread* my_thread, int key_id, filc_ptr info_ptr,
                                          filc_ptr enc_ptr, size_t enc_len, filc_ptr data_ptr,
                                          size_t data_len)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(key_id);
    PAS_UNUSED_PARAM(info_ptr);
    PAS_UNUSED_PARAM(enc_ptr);
    PAS_UNUSED_PARAM(enc_len);
    PAS_UNUSED_PARAM(data_ptr);
    PAS_UNUSED_PARAM(data_len);
    filc_internal_panic(NULL, "keyctl_pkey_decrypt not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    char* info = filc_check_and_get_tmp_str_or_null(my_thread, info_ptr);
    filc_check_read(enc_ptr, enc_len);
    filc_check_write(data_ptr, data_len);

    struct keyctl_pkey_params params;
    pas_zero_memory(&params, sizeof(params));
    params.key_id = key_id;
    params.in_len = enc_len;
    params.out_len = data_len;

    return FILC_SYSCALL(my_thread, syscall(SYS_keyctl, KEYCTL_PKEY_DECRYPT, &params, info,
                                           filc_ptr_ptr(enc_ptr), filc_ptr_ptr(data_ptr)));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

long filc_native_zsys_keyctl_pkey_sign(filc_thread* my_thread, int key_id, filc_ptr info_ptr,
                                       filc_ptr data_ptr, size_t data_len, filc_ptr sig_ptr,
                                       size_t sig_len)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(key_id);
    PAS_UNUSED_PARAM(info_ptr);
    PAS_UNUSED_PARAM(data_ptr);
    PAS_UNUSED_PARAM(data_len);
    PAS_UNUSED_PARAM(sig_ptr);
    PAS_UNUSED_PARAM(sig_len);
    filc_internal_panic(NULL, "keyctl_pkey_sign not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    char* info = filc_check_and_get_tmp_str_or_null(my_thread, info_ptr);
    filc_check_read(data_ptr, data_len);
    filc_check_write(sig_ptr, sig_len);

    struct keyctl_pkey_params params;
    pas_zero_memory(&params, sizeof(params));
    params.key_id = key_id;
    params.in_len = data_len;
    params.out_len = sig_len;

    return FILC_SYSCALL(my_thread, syscall(SYS_keyctl, KEYCTL_PKEY_SIGN, &params, info,
                                           filc_ptr_ptr(data_ptr), filc_ptr_ptr(sig_ptr)));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

long filc_native_zsys_keyctl_pkey_verify(filc_thread* my_thread, int key_id, filc_ptr info_ptr,
                                         filc_ptr data_ptr, size_t data_len, filc_ptr sig_ptr,
                                         size_t sig_len)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(key_id);
    PAS_UNUSED_PARAM(info_ptr);
    PAS_UNUSED_PARAM(data_ptr);
    PAS_UNUSED_PARAM(data_len);
    PAS_UNUSED_PARAM(sig_ptr);
    PAS_UNUSED_PARAM(sig_len);
    filc_internal_panic(NULL, "keyctl_pkey_verify not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    char* info = filc_check_and_get_tmp_str_or_null(my_thread, info_ptr);
    filc_check_read(data_ptr, data_len);
    filc_check_read(sig_ptr, sig_len);

    struct keyctl_pkey_params params;
    pas_zero_memory(&params, sizeof(params));
    params.key_id = key_id;
    params.in_len = data_len;
    params.in2_len = sig_len;

    return FILC_SYSCALL(my_thread, syscall(SYS_keyctl, KEYCTL_PKEY_VERIFY, &params, info,
                                           filc_ptr_ptr(data_ptr), filc_ptr_ptr(sig_ptr)));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

int filc_native_zsys_clock_adjtime(filc_thread* my_thread, int clock_id, filc_ptr buf_ptr)
{
#if PAS_COSMO
    PAS_UNUSED_PARAM(my_thread);
    PAS_UNUSED_PARAM(clock_id);
    PAS_UNUSED_PARAM(buf_ptr);
    filc_internal_panic(NULL, "clock_adjtime not supported.");
#else /* PAS_COSMO -> so !PAS_COSMO */
    filc_check_write(buf_ptr, sizeof(struct timex));
    return FILC_SYSCALL(my_thread, clock_adjtime(clock_id, (struct timex*)filc_ptr_ptr(buf_ptr)));
#endif /* PAS_COSMO -> so end of !PAS_COSMO */
}

void filc_native_zsys_abort(filc_thread* my_thread)
{
    filc_exit(my_thread);
    abort();
    PAS_ASSERT(!"Should not get here");
}

filc_ptr filc_native_zthread_self(filc_thread* my_thread)
{
    static const bool verbose = false;
    filc_ptr result = filc_ptr_for_special_payload_with_manual_tracking(my_thread->carrier);
    if (verbose)
        pas_log("my_thread = %p, zthread_self result = %s\n", my_thread, filc_ptr_to_new_string(result));
    return result;
}

unsigned filc_native_zthread_get_id(filc_thread* my_thread, filc_ptr thread_ptr)
{
    PAS_UNUSED_PARAM(my_thread);
    check_zthread(thread_ptr);
    filc_thread* thread = (filc_thread*)filc_ptr_ptr(thread_ptr);
    PAS_ASSERT(thread->has_initialized);
    return thread->tid;
}

unsigned filc_native_zthread_self_id(filc_thread* my_thread)
{
    PAS_ASSERT(my_thread->tid);
    PAS_ASSERT(my_thread->carrier->has_initialized);
    return my_thread->tid;
}

filc_ptr filc_native_zthread_get_cookie(filc_thread* my_thread, filc_ptr thread_ptr)
{
    PAS_UNUSED_PARAM(my_thread);
    check_zthread(thread_ptr);
    filc_thread* thread = (filc_thread*)filc_ptr_ptr(thread_ptr);
    return filc_flight_ptr_load_with_manual_tracking(&thread->cookie_ptr);
}

void filc_native_zthread_set_self_cookie(filc_thread* my_thread, filc_ptr cookie_ptr)
{
    static const bool verbose = false;
    if (verbose) {
        pas_log("setting cookie: ");
        filc_ptr_dump(cookie_ptr, pas_log_stream);
        pas_log("\n");
    }
    filc_flight_ptr_store(my_thread, &my_thread->cookie_ptr, cookie_ptr);
    filc_flight_ptr_store(my_thread, &my_thread->carrier->cookie_ptr, cookie_ptr);
    if (verbose) {
        pas_log("cookie lower: %p\n", my_thread->cookie_ptr.lower);
        pas_log("cookie ptr: %p\n", my_thread->cookie_ptr.ptr);
    }
}

#if FILC_HAS_FIBER_CONTEXT
/* The thread exits while it runs a fiber. Continue under the execution of the thread itself, but on the
   stack of the fiber until the signals are handled. */
static filc_thread* leave_fiber_for_thread_exit(filc_thread* exec)
{
    filc_thread* carrier = exec->carrier;

    PAS_ASSERT(!exec->special_signal_deferral_depth);
    exec->top_frame = NULL;
    while (exec->top_native_frame) {
        if (exec->top_native_frame->locked)
            filc_unlock_top_native_frame(exec);
        filc_pop_native_frame(exec, exec->top_native_frame);
    }
    exec->allocation_roots.size = 0;

    carrier->stack_limit = exec->stack_limit;
    carrier->stack_top = exec->stack_top;
    carrier->special_signal_deferral_depth = 0;
    switch_exec(carrier, exec, carrier);
    return carrier;
}
#endif /* FILC_HAS_FIBER_CONTEXT */

PAS_NO_RETURN static void finish_thread_exit(filc_thread* thread);

void filc_native_zthread_exit(filc_thread* thread, filc_ptr result)
{
    static const bool verbose = false;

#if FILC_HAS_FIBER_CONTEXT
    if (thread->carrier != thread)
        thread = leave_fiber_for_thread_exit(thread);
#endif /* FILC_HAS_FIBER_CONTEXT */

    unsigned tid = thread->tid;
    PAS_ASSERT(tid);
    PAS_ASSERT(tid == (unsigned)gettid());
    
    if (verbose)
        pas_log("thread %u main function returned\n", tid);

    pas_system_mutex_lock(&thread->lock);
    PAS_ASSERT(!thread->has_stopped);
    PAS_ASSERT(thread->thread);
    PAS_ASSERT(thread->thread == pthread_self());
    filc_flight_ptr_store(thread, &thread->result_ptr, result);
    pas_system_mutex_unlock(&thread->lock);

    thread->top_frame = NULL;
    while (thread->top_native_frame) {
        if (thread->top_native_frame->locked)
            filc_unlock_top_native_frame(thread);
        filc_pop_native_frame(thread, thread->top_native_frame);
    }
    thread->allocation_roots.size = 0;
#if FILC_HAS_FIBER_CONTEXT
    retire_native_stack_fiber_context(thread);
#endif /* FILC_HAS_FIBER_CONTEXT */

    sigset_t set;
    pas_reasonably_fill_sigset(&set);
    if (verbose)
        pas_log("%s: blocking signals\n", __PRETTY_FUNCTION__);
    PAS_ASSERT(!pthread_sigmask(SIG_SETMASK, &set, NULL));

    /* Make sure that we handle all signals before we get to the exit below. */
    handle_deferred_signals(thread);

#if FILC_HAS_FIBER_CONTEXT
    /* If we are on the stack of a fiber, then nothing keeps that stack alive once the GC no longer
       sees this thread. So, do the rest on the thread's own stack. */
    if (thread->current_fiber_context
        && filc_fiber_context_is_on_fiber_stack(thread->current_fiber_context))
        _longjmp(*thread->exit_jmp_buf, 1);
#endif /* FILC_HAS_FIBER_CONTEXT */

    finish_thread_exit(thread);
}

#if FILC_HAS_FIBER_CONTEXT
void filc_thread_exit_after_jump(void)
{
    finish_thread_exit(filc_get_my_thread());
}
#endif /* FILC_HAS_FIBER_CONTEXT */

static void finish_thread_exit(filc_thread* thread)
{
    static const bool verbose = false;

    unsigned tid = thread->tid;

#if FILC_HAS_FIBER_CONTEXT
    thread->current_fiber_context = NULL;
    drain_grey_fibers(thread);
#endif /* FILC_HAS_FIBER_CONTEXT */

    /* Free the compiler-cache outline buffers. They exist only to serve Fil-C ABI calls: they hold
       the outline argument/return slots that instrumented code accesses via
       filc_thread_cc_slot_at_offset() and filc_thread_cc_aux_slot_at_offset(). The last thing this
       thread does that can make a Fil-C ABI call is running the user signal handlers inside
       handle_deferred_signals() above; everything that follows is pure runtime bookkeeping. So
       this is the earliest point at which the buffers are dead, and freeing them here keeps the
       TLC operations below tidy: pas_thread_local_cache_destroy() below is the last thing this
       thread does with the libpas allocators while it can still be stopped. */
    bmalloc_deallocate(thread->cc_outline_buffer);
    bmalloc_deallocate(thread->cc_outline_aux_buffer);

    fugc_donate(&thread->mark_stack);
    filc_thread_stop_allocators(thread);
    thread->tid = 0;
    thread->is_stopping = true;
    filc_thread_undo_create(thread);
    pas_thread_local_cache_destroy(pas_lock_is_not_held);

    /* The TLC lifecycle of this thread ends right here, while the thread is still entered and
       therefore still visible to filc_stop_the_world(). Everything this thread does from this
       point on must neither create nor destroy a TLC, and after the filc_exit() below it must not
       acquire any pas locks at all. That's because once we filc_exit() and filc_thread_dispose()
       below, this thread is invisible to filc_stop_the_world(), to fugc and scavenger suspension,
       and to fork()'s thread-list walk - yet musl will still run pthread-exit teardown for this
       thread, all the way through __pthread_tsd_run_dtors().

       The fast-TLS slot is what protects us. Setting it to PAS_FAST_TLS_DESTROYED (the same
       marker that pas_fast_tls_destructor() sets) tells libpas that this thread will never have
       a TLC again: pas_thread_local_cache_can_set() returns false from now on, so no libpas
       allocation or deallocation that the remaining exit path or the pthread-exit teardown does
       can lazily create a fresh TLC. This is a same-thread store to pas_fast_tls_variable
       (pas_fast_tls_set() only touches the pthread key for values other than
       PAS_FAST_TLS_DESTROYED), and it relies on pas_thread_local_cache_destroy() above having
       already cleared the pthread key to NULL - so musl's __pthread_tsd_run_dtors() will not
       call pas_fast_tls_destructor() for this thread at all.

       Without this marker, any libpas deallocation or allocation below with no TLC present would
       go down the slow paths that exist for exactly this "thread is exiting" case - for example
       pas_try_deallocate_slow_no_cache() in pas_deallocate.c calls pas_thread_local_cache_get()
       whenever pas_thread_local_cache_can_set() is true - lazily creating a brand new TLC and
       registering it in the pthread key. pthread_exit() below would then run musl's
       __pthread_tsd_run_dtors(), which would call pas_fast_tls_destructor() for that fresh TLC,
       and that destructor's destroy() would acquire pas_heap_lock (see pas_thread_local_cache.c)
       at a point where this thread is no longer visible to anything that synchronizes with
       fork(). A fork() whose clone() lands in that window leaves its CoW child holding the
       pas_heap_lock word with no owner that will ever release it, and the child's first heap-lock
       operation then futex-deadlocks forever. */
    pas_thread_local_cache_set_impl((pas_thread_local_cache*)PAS_FAST_TLS_DESTROYED);
    PAS_ASSERT(!pas_thread_local_cache_can_set());

    filc_exit(thread);

    pas_system_mutex_lock(&thread->lock);
    PAS_ASSERT(!thread->has_stopped);
    PAS_ASSERT(thread->thread);
    PAS_ASSERT(!(thread->state & FILC_THREAD_STATE_ENTERED));
    PAS_ASSERT(!(thread->state & FILC_THREAD_STATE_DEFERRED_SIGNAL));
    PAS_ASSERT(!thread->num_deferred_signals);
    PAS_ASSERT(!thread->first_signal_queue_chunk);
    PAS_ASSERT(!thread->last_signal_queue_chunk);
    thread->thread = PAS_NULL_SYSTEM_THREAD_ID;
    thread->has_stopped = true;
    pas_system_condition_broadcast(&thread->cond);
    pas_system_mutex_unlock(&thread->lock);
    
    if (verbose)
        pas_log("thread %u disposing\n", tid);

    filc_thread_dispose(thread);

    /* At this point, the GC no longer sees this thread except if the user is holding references to it.
       And since we're exited, the GC could run at any time. So the thread might be alive or it might be
       dead - we don't know. */

    /* This is the invariant that fork() relies on: from here until the thread is gone, its teardown
       must not create or destroy any TLC and must not acquire any pas locks. The fast-TLS slot is
       marked destroyed, so musl's __pthread_tsd_run_dtors() will not call pas_fast_tls_destructor()
       (the pthread key is NULL and pas_thread_local_cache_can_set() is false), and any libpas
       allocation or deallocation that the teardown does will take its no-TLC slow paths. Assert all
       of that so that a future change to this function that violates it fails loudly instead of
       reintroducing the fork() deadlock. */
    PAS_ASSERT(!pas_thread_local_cache_try_get());
    PAS_ASSERT(!pas_thread_local_cache_can_set());

    pthread_exit(NULL);

    PAS_ASSERT(!"Should not get here");
}

static void* start_thread(void* arg)
{
    static const bool verbose = false;
    
    filc_thread* thread;

    thread = (filc_thread*)arg;

    compute_and_set_stack_limit(thread);

    unsigned tid = gettid();
    if (verbose)
        pas_log("thread %u (%p) starting\n", tid, thread);

    PAS_ASSERT(thread->has_started);
    PAS_ASSERT(!thread->has_stopped);
    PAS_ASSERT(!thread->error_starting);

    PAS_ASSERT(!pthread_setspecific(filc_thread_key, thread));

    PAS_ASSERT(!pthread_sigmask(SIG_SETMASK, &thread->initial_blocked_sigs, NULL));
    
    filc_enter(thread);

    thread->tlc_node = verse_heap_get_thread_local_cache_node();
    thread->tlc_node_version = pas_thread_local_cache_node_version(thread->tlc_node);

    FILC_DEFINE_CATCHING_FRAME("start_thread");
    filc_push_frame(thread, frame);

    filc_native_frame native_frame;
    filc_push_native_frame(thread, &native_frame);

    filc_ptr zthread_ptr = filc_flight_ptr_load(thread, &thread->zthread_ptr);
    if (filc_ptr_ptr(zthread_ptr)) {
        filc_store_ptr(thread, zthread_ptr, 0,
                       filc_ptr_for_special_payload_with_manual_tracking(thread));
    }
    filc_ptr tid_ptr = filc_flight_ptr_load(thread, &thread->tid_ptr);
    if (filc_ptr_ptr(tid_ptr)) {
        filc_check_write(tid_ptr, sizeof(unsigned));
        *(unsigned*)filc_ptr_ptr(tid_ptr) = tid;
    }

    pas_system_mutex_lock(&thread->lock);
    PAS_ASSERT(!thread->thread);
    thread->tid = tid;
    thread->thread = pthread_self();
    thread->has_initialized = true;
    pas_system_condition_broadcast(&thread->cond);
    pas_system_mutex_unlock(&thread->lock);

    PAS_ASSERT(!pthread_detach(thread->thread));

    filc_ptr arg_ptr = filc_flight_ptr_load(thread, &thread->arg_ptr);
    filc_flight_ptr_store(thread, &thread->arg_ptr, filc_ptr_forge_null());

    if (verbose)
        pas_log("thread %u calling main function\n", tid);

#if FILC_HAS_FIBER_CONTEXT
    jmp_buf exit_jmp_buf;
    if (_setjmp(exit_jmp_buf))
        filc_thread_exit_after_jump();
    thread->exit_jmp_buf = &exit_jmp_buf;
#endif /* FILC_HAS_FIBER_CONTEXT */

    filc_exception_and_ptr result = filc_call_user_thread_main(
        thread, filc_flight_ptr_load(thread, &thread->thread_main), arg_ptr);
    if (result.has_exception)
        filc_user_panic(NULL, "unexpected exception thrown from thread main.");

    filc_native_zthread_exit(thread, result.value);

    PAS_ASSERT(!"Should not get here");
    return NULL;
}

bool filc_native_zthread_create2(filc_thread* my_thread, filc_ptr callback_ptr, filc_ptr arg_ptr,
                                 filc_ptr zthread_ptr, filc_ptr tid_ptr)
{
    FILC_CHECK(
        filc_did_run_deferred_global_ctors,
        NULL,
        "cannot create threads before global constructors have started being run.");
    filc_check_function_call(callback_ptr);
    filc_thread* thread = filc_thread_create_with_manual_tracking(my_thread);
    filc_thread_track_object(my_thread, filc_object_for_special_payload(thread));
    pas_system_mutex_lock(&thread->lock);
    /* I don't see how this could ever happen. */
    PAS_ASSERT(!thread->thread);
    PAS_ASSERT(filc_ptr_is_totally_null(thread->arg_ptr));
    PAS_ASSERT(filc_ptr_is_totally_null(thread->result_ptr));
    PAS_ASSERT(filc_ptr_is_totally_null(thread->cookie_ptr));
    filc_flight_ptr_store(my_thread, &thread->thread_main, callback_ptr);
    filc_flight_ptr_store(my_thread, &thread->arg_ptr, arg_ptr);
    filc_flight_ptr_store(my_thread, &thread->zthread_ptr, zthread_ptr);
    filc_flight_ptr_store(my_thread, &thread->tid_ptr, tid_ptr);
    pas_system_mutex_unlock(&thread->lock);
    filc_exit(my_thread);
    /* Make sure we don't create threads while in a handshake. This will hold the thread in the
       !has_started && !thread state, so if the soft handshake doesn't see it, that's fine. */
    filc_handshake_lock_lock();
    filc_wait_for_world_resumption_holding_lock();
    thread->has_started = true;
    pthread_t ignored_thread;
    sigset_t fullset;
    pas_reasonably_fill_sigset(&fullset);
    PAS_ASSERT(!pthread_sigmask(SIG_BLOCK, &fullset, &thread->initial_blocked_sigs));
    int result = pthread_create(&ignored_thread, NULL, start_thread, thread);
    PAS_ASSERT(!pthread_sigmask(SIG_SETMASK, &thread->initial_blocked_sigs, NULL));
    if (result)
        thread->has_started = false;
    filc_handshake_lock_unlock();
    if (result) {
        filc_enter(my_thread);
        pas_system_mutex_lock(&thread->lock);
        PAS_ASSERT(!thread->thread);
        thread->error_starting = true;
        filc_thread_undo_create(thread);
        thread->has_initialized = true;
        pas_system_condition_broadcast(&thread->cond);
        pas_system_mutex_unlock(&thread->lock);
        filc_thread_dispose(thread);
        filc_set_errno(result);
        return false;
    }
    pas_system_mutex_lock(&thread->lock);
    while (!thread->has_initialized)
        pas_system_condition_wait(&thread->cond, &thread->lock);
    pas_system_mutex_unlock(&thread->lock);
    filc_enter(my_thread);
    return true;
}

bool filc_native_zthread_join(filc_thread* my_thread, filc_ptr thread_ptr, filc_ptr result_ptr)
{
    check_zthread(thread_ptr);
    filc_thread* thread = (filc_thread*)filc_ptr_ptr(thread_ptr);
    PAS_ASSERT(!thread->is_fiber_exec);
    /* Should never happen because we'd never vend such a thread to the user. */
    PAS_ASSERT(thread->has_started);
    PAS_ASSERT(thread->has_initialized);
    PAS_ASSERT(!thread->error_starting);
    if (thread->forked) {
        filc_set_errno(ESRCH);
        return false;
    }
    filc_exit(my_thread);
    pas_system_mutex_lock(&thread->lock);
    /* Note that this loop doesn't have to worry about forked. If we forked and this ended up in a child,
       then this thread would be dead and we wouldn't care. */
    while (!thread->has_stopped)
        pas_system_condition_wait(&thread->cond, &thread->lock);
    pas_system_mutex_unlock(&thread->lock);
    filc_enter(my_thread);
    if (filc_ptr_ptr(result_ptr)) {
        filc_check_write(result_ptr, sizeof(void*));
        filc_store_ptr(my_thread, result_ptr, 0,
                       filc_flight_ptr_load(my_thread, &thread->result_ptr));
    }
    return true;
}

bool filc_native_zthread_kill(filc_thread* my_thread, filc_ptr thread_ptr, int sig)
{
    if (is_unsafe_signal_for_kill(sig)) {
        filc_set_errno(ENOSYS);
        return false;
    }
    check_zthread(thread_ptr);
    filc_thread* thread = (filc_thread*)filc_ptr_ptr(thread_ptr);
    PAS_ASSERT(!thread->is_fiber_exec);
    PAS_ASSERT(thread->has_initialized);
    filc_exit(my_thread);
    pas_system_mutex_lock(&thread->lock);
    bool result;
    int errno_to_set = 0;
    if (thread->thread) {
        int kill_result = pthread_kill(thread->thread, sig);
        if (!kill_result)
            result = true;
        else {
            result = false;
            errno_to_set = kill_result;
        }
    } else {
        errno_to_set = ESRCH;
        result = false;
    }
    pas_system_mutex_unlock(&thread->lock);
    filc_enter(my_thread);
    if (!result)
        filc_set_errno(errno_to_set);
    return result;
}

filc_ptr filc_native_zthread_stack_limit(filc_thread* my_thread, filc_ptr thread_ptr)
{
    PAS_UNUSED_PARAM(my_thread);
    check_zthread(thread_ptr);
    filc_thread* thread = (filc_thread*)filc_ptr_ptr(thread_ptr);
    PAS_ASSERT(!thread->is_fiber_exec);
    return filc_ptr_forge_invalid(thread->original_stack_limit.stack_limit);
}

filc_ptr filc_native_zthread_stack_top(filc_thread* my_thread, filc_ptr thread_ptr)
{
    PAS_UNUSED_PARAM(my_thread);
    check_zthread(thread_ptr);
    filc_thread* thread = (filc_thread*)filc_ptr_ptr(thread_ptr);
    PAS_ASSERT(!thread->is_fiber_exec);
    return filc_ptr_forge_invalid(thread->original_stack_limit.stack_top);
}

void filc_native_zincrement_signal_deferral_depth(filc_thread* my_thread)
{
    filc_increase_special_signal_deferral_depth(my_thread);
}

void filc_native_zdecrement_signal_deferral_depth(filc_thread* my_thread)
{
    filc_decrease_special_signal_deferral_depth(my_thread);
    filc_pollcheck(my_thread, NULL);
}

unsigned long long filc_native_zget_signal_deferral_depth(filc_thread* my_thread)
{
    return my_thread->special_signal_deferral_depth;
}

void filc_native_zdump_heap(filc_thread* my_thread, int fd)
{
    filc_exit(my_thread);
    filc_dump_heap(fd);
    filc_enter(my_thread);
}

void filc_native_zdump_stacks(filc_thread* my_thread)
{
    filc_exit(my_thread);
    filc_dump_stacks();
    filc_enter(my_thread);
}

void filc_thread_destroy_space_with_guard_page(filc_thread* my_thread)
{
    if (!my_thread->space_with_guard_page) {
        PAS_ASSERT(!my_thread->guard_page);
        return;
    }
    PAS_ASSERT(my_thread->guard_page > my_thread->space_with_guard_page);
    pas_page_malloc_deallocate(
        my_thread->space_with_guard_page,
        my_thread->guard_page - my_thread->space_with_guard_page + pas_page_malloc_alignment());
    my_thread->space_with_guard_page = NULL;
    my_thread->guard_page = NULL;
}

char* filc_thread_get_end_of_space_with_guard_page_with_size(filc_thread* my_thread,
                                                             size_t desired_size)
{
    static const bool verbose = false;
    if (!desired_size)
        desired_size = 1;
    my_thread = my_thread->carrier;
    PAS_ASSERT(my_thread->guard_page >= my_thread->space_with_guard_page);
    if ((size_t)(my_thread->guard_page - my_thread->space_with_guard_page) >= desired_size) {
        PAS_ASSERT(my_thread->space_with_guard_page);
        PAS_ASSERT(my_thread->guard_page);
        if (verbose)
            pas_log("returning existing guard page: %p\n", my_thread->guard_page);
        return my_thread->guard_page;
    }
    filc_thread_destroy_space_with_guard_page(my_thread);
    size_t size = pas_round_up_to_power_of_2(desired_size, pas_page_malloc_alignment());
    pas_aligned_allocation_result result = pas_page_malloc_try_allocate_without_deallocating_padding(
        size + pas_page_malloc_alignment(), pas_alignment_create_trivial(), pas_committed);
    PAS_ASSERT(!result.left_padding_size);
    PAS_ASSERT(!result.right_padding_size);
    pas_page_malloc_protect_reservation((char*)result.result + size, pas_page_malloc_alignment());
    my_thread->space_with_guard_page = (char*)result.result;
    my_thread->guard_page = (char*)result.result + size;
    if (verbose) {
        pas_log("created new space with guard page: %p, guard page: %p\n",
                my_thread->space_with_guard_page,
                my_thread->guard_page);
    }
    return (char*)result.result + size;
}

void filc_call_syscall_with_guarded_ptr(filc_thread* my_thread,
                                        filc_ptr arg_ptr,
                                        void (*syscall_callback)(void* guarded_arg,
                                                                 void* user_arg),
                                        void* user_arg)
{
    static const bool verbose = false;

    /* We get away with this because we're always either dynamically linked or we use -static-pie.
       Gnu.cpp in the clang driver turns -static into -static-pie for us to support this
       assumption. */
#if PAS_COSMO
    /* NOTE (cosmo flavor): cosmo programs are statically linked non-PIE, and
       cosmo's ape.lds does not move the image above 4GB, so pizlonated globals
       legally live just above 0x400000 - well below the musl flavor's
       min_address. */
    static const uintptr_t min_address = 0x10000;
#else /* PAS_COSMO -> so !PAS_COSMO */
    static const uintptr_t min_address = 0x100000000;
#endif /* PAS_COSMO -> so end of !PAS_COSMO */

    /* It's possible that someone is calling an ioctl that takes an int or long argument. But, we
       don't know if the ioctl will actually interpret the argument as an int or long - it might
       interpreter it as a pointer!
       
       So, we only allow passing an integer through to ioctl if we know that it cannot possibly be a
       valid pointer in userspace.
       
       If we ever find ioctls that require integers bigger than min_address, then they'd have to be
       special case by our wrapping. */
    if (filc_ptr_ptr(arg_ptr) < (void*)min_address) {
        if (filc_ptr_object(arg_ptr) && filc_ptr_ptr(arg_ptr) >= filc_ptr_lower(arg_ptr))
            pas_log("Unexpected arg_ptr = %s\n", filc_ptr_to_new_string(arg_ptr));
        PAS_ASSERT(!filc_ptr_object(arg_ptr) || filc_ptr_ptr(arg_ptr) < filc_ptr_lower(arg_ptr));
        filc_exit(my_thread);
        errno = 0;
        syscall_callback(filc_ptr_ptr(arg_ptr), user_arg);
        int my_errno = errno;
        filc_enter(my_thread);
        if (my_errno)
            filc_set_errno(my_errno);
        return;
    }

    size_t extent_limit = 128;
    char* base = (char*)filc_ptr_ptr(arg_ptr);
    filc_object* object = filc_ptr_object(arg_ptr);
    size_t maximum_extent = filc_ptr_available(arg_ptr);
    if (verbose)
        pas_log("maximum_extent = %zu\n", maximum_extent);
    filc_check_read(arg_ptr, maximum_extent);
    for(;;) {
        size_t limited_extent = pas_min_uintptr(maximum_extent, extent_limit);
        if (verbose)
            pas_log("limited_extent = %zu\n", limited_extent);

        char* input_copy = (char*)bmalloc_allocate(limited_extent);
        memcpy(input_copy, filc_ptr_ptr(arg_ptr), limited_extent);

        char* start_of_space =
            filc_thread_get_end_of_space_with_guard_page_with_size(my_thread, limited_extent)
            - limited_extent;
        if (verbose)
            pas_log("start_of_space = %p\n", start_of_space);
        memcpy(start_of_space, input_copy, limited_extent);

        filc_exit(my_thread);
        errno = 0;
        syscall_callback(start_of_space, user_arg);
        int my_errno = errno;
        filc_enter(my_thread);
        if (my_errno != EFAULT) {
            if (!my_errno) {
                size_t index;
                bool is_same = true;
                for (index = 0; index < limited_extent; ++index) {
                    if (start_of_space[index] != input_copy[index]) {
                        is_same = false;
                        break;
                    }
                }
                if (!is_same) {
                    filc_check_write(arg_ptr, limited_extent);
                    memcpy(base, start_of_space, limited_extent);
                }
            }
            if (my_errno)
                filc_set_errno(my_errno);
            bmalloc_deallocate(input_copy);
            return;
        }

        bmalloc_deallocate(input_copy);
        if (extent_limit > limited_extent) {
            filc_safety_panic(
                NULL,
                "was only able to pass %zu int bytes to the syscall but the kernel wanted more "
                "(arg ptr = %s).",
                limited_extent, filc_ptr_to_new_string(arg_ptr));
        }
        PAS_ASSERT(!pas_mul_uintptr_overflow(extent_limit, 2, &extent_limit));
    }
}

size_t filc_add_size(size_t a, size_t b)
{
    size_t result;
    FILC_CHECK(
        !pas_add_uintptr_overflow(a, b, &result),
        NULL,
        "addition %zu + %zu overflowed", a, b);
    return result;
}

size_t filc_mul_size(size_t a, size_t b)
{
    size_t result;
    FILC_CHECK(
        !pas_mul_uintptr_overflow(a, b, &result),
        NULL,
        "multiplication %zu * %zu overflowed", a, b);
    return result;
}

void filc_native_zset_quiet_panic(filc_thread* my_thread, bool value)
{
    PAS_UNUSED_PARAM(my_thread);
    filc_quiet_panic = value;
}

bool filc_native_zget_quiet_panic(filc_thread* my_thread)
{
    PAS_UNUSED_PARAM(my_thread);
    return filc_quiet_panic;
}

void filc_native_zsetproctitle(filc_thread* my_thread, filc_ptr title_ptr)
{
    filc_setproctitle(filc_check_and_get_tmp_str(my_thread, title_ptr));
}

void filc_get_bool_env(const char* name, bool* value_ptr)
{
    char* value = secure_getenv(name);
    if (!value)
        return;
    if (!strcmp(value, "1") ||
        !strcasecmp(value, "yes") ||
        !strcasecmp(value, "true")) {
        *value_ptr = true;
        return;
    }
    if (!strcmp(value, "0") ||
        !strcasecmp(value, "no") ||
        !strcasecmp(value, "false")) {
        *value_ptr = false;
        return;
    }
    pas_panic("invalid environment variable %s value: %s (expected boolean like 1, yes, true, 0, no, "
              "or false)\n", name, value);
}

void filc_get_unsigned_env(const char* name, unsigned* value_ptr)
{
    char* value = secure_getenv(name);
    if (!value)
        return;
    unsigned result;
    if (sscanf(value, "%u", &result) == 1) {
        *value_ptr = result;
        return;
    }
    pas_panic("invalid environment variable %s value: %s (expected decimal unsigned int)\n",
              name, value);
}

void filc_get_size_env(const char* name, size_t* value_ptr)
{
    char* value = secure_getenv(name);
    if (!value)
        return;
    size_t result;
    if (sscanf(value, "%zu", &result) == 1) {
        *value_ptr = result;
        return;
    }
    pas_panic("invalid environment variable %s value: %s (expected decimal byte size)\n",
              name, value);
}

void filc_get_double_env(const char* name, double* value_ptr)
{
    char* value = secure_getenv(name);
    if (!value)
        return;
    double result;
    if (sscanf(value, "%lf", &result) == 1) {
        *value_ptr = result;
        return;
    }
    pas_panic("invalid environment variable %s value: %s (expected decimal real number)\n",
              name, value);
}

int filc_native_zmath_finitel(filc_thread* my_thread, long double value)
{
    PAS_UNUSED_PARAM(my_thread);
#if PAS_GLIBC
    return finitel(value);
#else
    PAS_UNUSED_PARAM(value);
    filc_internal_panic(NULL, "finitel not implemented.");
    return 0;
#endif
}

long double filc_native_zmath_scalbnl(filc_thread* my_thread, long double value, int exp)
{
    PAS_UNUSED_PARAM(my_thread);
    return scalbnl(value, exp);
}

long double filc_native_zmath_exp2l(filc_thread* my_thread, long double value)
{
    PAS_UNUSED_PARAM(my_thread);
#ifdef FILC_YOLO_MATH_HACKS
    extern long double __ieee754_exp2l(long double value);
    return __ieee754_exp2l(value);
#else
    PAS_UNUSED_PARAM(value);
    filc_internal_panic(NULL, "exp2l not implemented.");
    return 0;
#endif
}

long double filc_native_zmath_scalbl(filc_thread* my_thread, long double value, long double exp)
{
    PAS_UNUSED_PARAM(my_thread);
#ifdef FILC_YOLO_MATH_HACKS
    extern long double __ieee754_scalbl(long double value, long double exp);
    return __ieee754_scalbl(value, exp);
#else
    PAS_UNUSED_PARAM(value);
    PAS_UNUSED_PARAM(exp);
    filc_internal_panic(NULL, "scalbl not implemented.");
    return 0;
#endif
}

long double filc_native_zmath_exp10l(filc_thread* my_thread, long double value)
{
    PAS_UNUSED_PARAM(my_thread);
#ifdef FILC_YOLO_MATH_HACKS
    extern long double __ieee754_exp10l(long double value);
    return __ieee754_exp10l(value);
#else
    PAS_UNUSED_PARAM(value);
    filc_internal_panic(NULL, "exp10l not implemented.");
    return 0;
#endif
}

long double filc_native_zmath_expm1l(filc_thread* my_thread, long double value)
{
    PAS_UNUSED_PARAM(my_thread);
    return expm1l(value);
}

long double filc_native_zmath_expl(filc_thread* my_thread, long double value)
{
    PAS_UNUSED_PARAM(my_thread);
#ifdef FILC_YOLO_MATH_HACKS
    extern long double __ieee754_expl(long double value);
    return __ieee754_expl(value);
#else
    PAS_UNUSED_PARAM(value);
    filc_internal_panic(NULL, "expl not implemented.");
    return 0;
#endif
}

long double filc_native_zmath_fmodl(filc_thread* my_thread, long double x, long double y)
{
    PAS_UNUSED_PARAM(my_thread);
#ifdef FILC_YOLO_MATH_HACKS
    extern long double __ieee754_fmodl(long double x, long double y);
    return __ieee754_fmodl(x, y);
#else
    PAS_UNUSED_PARAM(x);
    PAS_UNUSED_PARAM(y);
    filc_internal_panic(NULL, "fmodl not implemented.");
    return 0;
#endif
}

long double filc_native_zmath_ilogbl(filc_thread* my_thread, long double value)
{
    PAS_UNUSED_PARAM(my_thread);
#ifdef FILC_YOLO_MATH_HACKS
    extern long double __ieee754_ilogbl(long double value);
    return __ieee754_ilogbl(value);
#else
    PAS_UNUSED_PARAM(value);
    filc_internal_panic(NULL, "ilogbl not implemented.");
    return 0;
#endif
}

long double filc_native_zmath_log10l(filc_thread* my_thread, long double value)
{
    PAS_UNUSED_PARAM(my_thread);
#ifdef FILC_YOLO_MATH_HACKS
    extern long double __ieee754_log10l(long double value);
    return __ieee754_log10l(value);
#else
    PAS_UNUSED_PARAM(value);
    filc_internal_panic(NULL, "log10l not implemented.");
    return 0;
#endif
}

long double filc_native_zmath_log10l_finite(filc_thread* my_thread, long double value)
{
    PAS_UNUSED_PARAM(my_thread);
#ifdef FILC_YOLO_MATH_HACKS
    extern long double __log10l_finite(long double value);
    return __log10l_finite(value);
#else
    PAS_UNUSED_PARAM(value);
    filc_internal_panic(NULL, "log10l_finite not implemented.");
    return 0;
#endif
}

long double filc_native_zmath_log2l(filc_thread* my_thread, long double value)
{
    PAS_UNUSED_PARAM(my_thread);
#ifdef FILC_YOLO_MATH_HACKS
    extern long double __ieee754_log2l(long double value);
    return __ieee754_log2l(value);
#else
    PAS_UNUSED_PARAM(value);
    filc_internal_panic(NULL, "log2l not implemented.");
    return 0;
#endif
}

long double filc_native_zmath_log2l_finite(filc_thread* my_thread, long double value)
{
    PAS_UNUSED_PARAM(my_thread);
#ifdef FILC_YOLO_MATH_HACKS
    extern long double __log2l_finite(long double value);
    return __log2l_finite(value);
#else
    PAS_UNUSED_PARAM(value);
    filc_internal_panic(NULL, "log2l_finite not implemented.");
    return 0;
#endif
}

long double filc_native_zmath_logl(filc_thread* my_thread, long double value)
{
    PAS_UNUSED_PARAM(my_thread);
#ifdef FILC_YOLO_MATH_HACKS
    extern long double __ieee754_logl(long double value);
    return __ieee754_logl(value);
#else
    PAS_UNUSED_PARAM(value);
    filc_internal_panic(NULL, "logl not implemented.");
    return 0;
#endif
}

long double filc_native_zmath_logl_finite(filc_thread* my_thread, long double value)
{
    PAS_UNUSED_PARAM(my_thread);
#ifdef FILC_YOLO_MATH_HACKS
    extern long double __logl_finite(long double value);
    return __logl_finite(value);
#else
    PAS_UNUSED_PARAM(value);
    filc_internal_panic(NULL, "logl_finite not implemented.");
    return 0;
#endif
}

long double filc_native_zmath_powl(filc_thread* my_thread, long double x, long double y)
{
    PAS_UNUSED_PARAM(my_thread);
#ifdef FILC_YOLO_MATH_HACKS
    extern long double __ieee754_powl(long double x, long double y);
    return __ieee754_powl(x, y);
#else
    PAS_UNUSED_PARAM(x);
    PAS_UNUSED_PARAM(y);
    filc_internal_panic(NULL, "powl not implemented.");
    return 0;
#endif
}

long double filc_native_zmath_remainderl(filc_thread* my_thread, long double x, long double y)
{
    PAS_UNUSED_PARAM(my_thread);
#ifdef FILC_YOLO_MATH_HACKS
    extern long double __ieee754_remainderl(long double x, long double y);
    return __ieee754_remainderl(x, y);
#else
    PAS_UNUSED_PARAM(x);
    PAS_UNUSED_PARAM(y);
    filc_internal_panic(NULL, "remainderl not implemented.");
    return 0;
#endif
}

long long filc_native_zmath_llrintl(filc_thread* my_thread, long double value)
{
    PAS_UNUSED_PARAM(my_thread);
    return llrintl(value);
}

long double filc_native_zmath_log1pl(filc_thread* my_thread, long double value)
{
    PAS_UNUSED_PARAM(my_thread);
    return log1pl(value);
}

long double filc_native_zmath_nearbyintl(filc_thread* my_thread, long double value)
{
    PAS_UNUSED_PARAM(my_thread);
    return nearbyintl(value);
}

long double filc_native_zmath_acosl(filc_thread* my_thread, long double value)
{
    PAS_UNUSED_PARAM(my_thread);
    return acosl(value);
}

long double filc_native_zmath_atan2l(filc_thread* my_thread, long double y, long double x)
{
    PAS_UNUSED_PARAM(my_thread);
    return atan2l(y, x);
}

long double filc_native_zmath_atanl(filc_thread* my_thread, long double value)
{
    PAS_UNUSED_PARAM(my_thread);
    return atanl(value);
}

long double filc_native_zmath_logbl(filc_thread* my_thread, long double value)
{
    PAS_UNUSED_PARAM(my_thread);
    return logbl(value);
}

long double filc_native_zmath_significandl(filc_thread* my_thread, long double value)
{
    PAS_UNUSED_PARAM(my_thread);
#if PAS_GLIBC
    return significandl(value);
#else
    PAS_UNUSED_PARAM(value);
    filc_internal_panic(NULL, "significandl not implemented.");
    return 0.;
#endif
}

unsigned filc_native_zmath_getcw(filc_thread* my_thread)
{
    PAS_UNUSED_PARAM(my_thread);
#if defined(__x86_64__)
    unsigned result;
    asm volatile ("fnstcw %0" : "=m"(result));
    return result;
#elif defined(__aarch64__)
    /* On AArch64 the "control word" that glibc's _FPU_GETCW wants is FPCR.
       This is only ever executed inside the runtime (libpas is compiled with
       the host compiler as yolo code), so inline asm is fine here. */
    unsigned long result;
    asm volatile ("mrs %0, fpcr" : "=r"(result));
    return (unsigned)result;
#else
    filc_internal_panic(NULL, "zmath_getcw not implemented on this architecture.");
#endif
}

void filc_native_zmath_setcw(filc_thread* my_thread, unsigned cw)
{
    PAS_UNUSED_PARAM(my_thread);
#if defined(__x86_64__)
    asm volatile ("fldcw %0" : : "m"(cw));
#elif defined(__aarch64__)
    asm volatile ("msr fpcr, %0" : : "r"((unsigned long)cw));
#else
    PAS_UNUSED_PARAM(cw);
    filc_internal_panic(NULL, "zmath_setcw not implemented on this architecture.");
#endif
}

unsigned filc_native_zmath_getfpsr(filc_thread* my_thread)
{
    PAS_UNUSED_PARAM(my_thread);
#if defined(__aarch64__)
    unsigned long result;
    asm volatile ("mrs %0, fpsr" : "=r"(result));
    return (unsigned)result;
#else
    filc_internal_panic(NULL, "zmath_getfpsr not implemented on this architecture.");
#endif
}

void filc_native_zmath_setfpsr(filc_thread* my_thread, unsigned fpsr)
{
    PAS_UNUSED_PARAM(my_thread);
#if defined(__aarch64__)
    asm volatile ("msr fpsr, %0" : : "r"((unsigned long)fpsr));
#else
    PAS_UNUSED_PARAM(fpsr);
    filc_internal_panic(NULL, "zmath_setfpsr not implemented on this architecture.");
#endif
}

void filc_native_zmath_feclearexcept(filc_thread* my_thread, int excepts)
{
    PAS_UNUSED_PARAM(my_thread);
    PAS_ASSERT(!feclearexcept(excepts));
}

int filc_native_zmath_feenableexcept(filc_thread* my_thread, int excepts)
{
    PAS_UNUSED_PARAM(my_thread);
#ifdef __USE_GNU
    return feenableexcept(excepts);
#else
    PAS_UNUSED_PARAM(excepts);
    filc_internal_panic(NULL, "feenableexcept not implemented.");
    return 0;
#endif
}

int filc_native_zmath_fetestexcept(filc_thread* my_thread, int excepts)
{
    PAS_UNUSED_PARAM(my_thread);
    return fetestexcept(excepts);
}

int filc_native_zmath_feraiseexcept(filc_thread* my_thread, int excepts)
{
    PAS_UNUSED_PARAM(my_thread);
    return feraiseexcept(excepts);
}

int filc_native_zmath_fegetround(filc_thread* my_thread)
{
    PAS_UNUSED_PARAM(my_thread);
    return fegetround();
}

int filc_native_zmath_fesetround(filc_thread* my_thread, int round)
{
    PAS_UNUSED_PARAM(my_thread);
    return fesetround(round);
}

int filc_native_zmath_fegetenv(filc_thread* my_thread, filc_ptr envp_ptr)
{
    PAS_UNUSED_PARAM(my_thread);
    filc_check_write(envp_ptr, sizeof(fenv_t));
    return fegetenv((fenv_t*)filc_ptr_ptr(envp_ptr));
}

int filc_native_zmath_fesetenv(filc_thread* my_thread, filc_ptr envp_ptr)
{
    PAS_UNUSED_PARAM(my_thread);
    if (filc_ptr_ptr(envp_ptr) == (const void*)FE_DFL_ENV && !filc_ptr_lower(envp_ptr))
        return fesetenv(FE_DFL_ENV);
    filc_check_read(envp_ptr, sizeof(fenv_t));
    return fesetenv((const fenv_t*)filc_ptr_ptr(envp_ptr));
}

void filc_native_zdebug_dump_top_frame(filc_thread* my_thread)
{
    filc_frame* frame = my_thread->top_frame->parent;
    PAS_ASSERT(frame->origin);
    const filc_function_origin* function_origin = filc_origin_get_function_origin(frame->origin);
    PAS_ASSERT(function_origin);
    pas_log("Dumping roots for ");
    filc_origin_dump_all_inline(frame->origin, "; ", pas_log_stream);
    pas_log(" with num_lowers_ish = %u, num_setjmps = %u, num_stack_auxes = %u\n",
            function_origin->base.num_lowers_ish,
            function_origin->num_setjmps,
            function_origin->num_stack_auxes);
    PAS_ASSERT(function_origin->base.num_lowers_ish < UINT_MAX);
    size_t index;
    for (index = function_origin->base.num_lowers_ish; index--;) {
        pas_log("    lower[%zu] = %p\n", index, frame->lowers[index]);
        if (filc_function_origin_lower_index_is_stack_aux(function_origin, index)) {
            filc_stack_aux* stack_aux = (filc_stack_aux*)frame->lowers[index];
            if (!stack_aux) {
                pas_log("        Skipping null stack aux\n");
                continue;
            }
            pas_log("        stack aux %p with num_lowers = %zu\n",
                    stack_aux, stack_aux->num_lowers);
            PAS_ASSERT(stack_aux->num_lowers < UINT_MAX);
            size_t aux_index;
            for (aux_index = stack_aux->num_lowers; aux_index--;) {
                pas_log("            Found thread root in stack aux %p\n",
                        stack_aux->lowers[aux_index]);
            }
            continue;
        }
        pas_log("    Found thread root %p\n", frame->lowers[index]);
    }
}

PAS_END_EXTERN_C;

#endif /* PAS_ENABLE_FILC */

#endif /* LIBPAS_ENABLED */


