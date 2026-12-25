#!/bin/sh
#
# Copyright (c) 2025-2026 Epic Games, Inc. All Rights Reserved.
# Copyright (c) 2026 Filip Pizlo. All Rights Reserved.
#
# Redistribution and use in source and binary forms, with or without
# modification, are permitted provided that the following conditions
# are met:
# 1. Redistributions of source code must retain the above copyright
#    notice, this list of conditions and the following disclaimer.
# 2. Redistributions in binary form must reproduce the above copyright
#    notice, this list of conditions and the following disclaimer in the
#    documentation and/or other materials provided with the distribution.
#
# THIS SOFTWARE IS PROVIDED BY FILIP PIZLO ``AS IS'' AND ANY
# EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
# IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
# PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL FILIP PIZLO OR
# CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
# EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
# PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
# PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY
# OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
# (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
# OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

set -e

VERSION="0.688"

# This gets replaced with a literal when we copy the script into the install package.
ARCH=$(uname -m)

usage() {
    echo "Usage: ./setup.sh [OPTIONS]"
    echo
    echo "Install the Fil-C /opt/fil distribution version $VERSION for $ARCH."
    echo
    echo "Fil-C is a memory-safe implementation of C and C++ that prevents all memory"
    echo "safety errors (out-of-bounds access, use-after-free, type confusion, etc.)"
    echo "while maintaining full C/C++ compatibility."
    echo
    echo "/opt/fil is a self-contained directory containing the Fil-C compiler"
    echo "(filcc/fil++), its runtime, and a collection of common programs and libraries"
    echo "that have been compiled with Fil-C for memory safety. After installation, add"
    echo "/opt/fil/bin to your PATH to use the memory-safe tools."
    echo
    echo "This installer extracts fil.tar.xz to /opt/fil and optionally configures SSH"
    echo "(host keys, sshd user/group, config files) for the memory-safe OpenSSH server"
    echo "included in the distribution."
    echo
    echo "Options:"
    echo "  -h, --help          Show this help message and exit"
    echo "  -u, --unattended    Non-interactive install: extract to /opt/fil without any"
    echo "                      prompts, declining all optional system configuration"
    echo "                      (SSH setup, etc.)"
    echo "      --full-setup    Used with -u/--unattended: also accept all optional system"
    echo "                      configuration without prompting. Requires --unattended."
    echo "                      WARNING: This may modify your system outside of /opt/fil,"
    echo "                      including creating users/groups, writing to /etc/ssh,"
    echo "                      changing file permissions, and editing systemd"
    echo "                      configuration. Use with care."
    echo "      --ssh-setup     Re-run only the SSH-related parts of setup against an"
    echo "                      existing /opt/fil installation. Does not extract the"
    echo "                      tarball. Useful for retrying SSH/SELinux/systemd setup"
    echo "                      after fixing a prerequisite. Idempotent: skips steps"
    echo "                      that are already done."
    exit 0
}

UNATTENDED=false
FULL_SETUP=false
SSH_SETUP_ONLY=false

OPTS=$(getopt -o hu -l help,unattended,full-setup,ssh-setup -n './setup.sh' -- "$@") || {
    echo "Try './setup.sh --help' for more information."
    exit 1
}
eval set -- "$OPTS"

while true; do
    case "$1" in
        -h|--help)
            usage
            ;;
        -u|--unattended)
            UNATTENDED=true
            shift
            ;;
        --full-setup)
            FULL_SETUP=true
            shift
            ;;
        --ssh-setup)
            SSH_SETUP_ONLY=true
            shift
            ;;
        --)
            shift
            break
            ;;
        *)
            echo "ERROR: Unexpected option: $1"
            echo "Try './setup.sh --help' for more information."
            exit 1
            ;;
    esac
done

if [ "$FULL_SETUP" = true ] && [ "$UNATTENDED" = false ]; then
    echo "ERROR: --full-setup requires -u/--unattended."
    echo "Try './setup.sh --help' for more information."
    exit 1
fi

echo "================================================================================"
if [ "$SSH_SETUP_ONLY" = true ]; then
    heading="Fil-C $VERSION SSH Setup (Re-run)"
else
    heading="Fil-C $VERSION $ARCH /opt/fil Distribution"
fi
printf "%*s%s\n" $(((80 - ${#heading}) / 2)) "" "$heading"
echo "================================================================================"
echo
if [ "$SSH_SETUP_ONLY" = true ]; then
    echo "This is the --ssh-setup mode of the Fil-C installer. It will re-run only the"
    echo "SSH-related parts of setup against the existing /opt/fil installation. It will"
    echo "not extract any files. Each step is idempotent and will skip work that has"
    echo "already been done."
    echo
    echo "THIS SOFTWARE IS PROVIDED \"AS IS\", WITHOUT WARRANTY OF ANY KIND."
    echo "********************************************************************************"
    echo
else
    echo "This distribution includes the Fil-C compiler (filcc/fil++) and runtime and"
    echo "these memory safe programs and libraries compiled with Fil-C:"
    echo
    echo "    acl     attr     bash     binutils blake3  brotli    bzip2     coreutils"
    echo "    curl    dash     diff     find     flex    gawk      git       glibc"
    echo "    grep    gzip     icu4c    keyutils krb5    less      libaudit  libc++"
    echo "    libedit libevent libidn2  libpq    libpsl  libtasn1  libuv     libxml2"
    echo "    lz4     m4       make     mg       nghttp2 openssh   openssl   p11-kit"
    echo "    pam     patch    patchelf pcre2    pkgconf procps-ng psmisc    readline"
    echo "    rsync   sed      selinux  sudo     tar     tmux      unistring unzip"
    echo "    wget    xxhash   xz       zip      zlib    zsh       zstd"
    echo
    echo "THIS SOFTWARE IS PROVIDED \"AS IS\", WITHOUT WARRANTY OF ANY KIND."
    echo "********************************************************************************"
    echo
fi

if [ "$ARCH" != "$(uname -m)" ]; then
    echo "ERROR: This installer is intended for $ARCH, but you're on $(uname -m)."
    echo "Visit https://fil-c.org/install_optfil to find the right package for your"
    echo "system."
    exit 1
fi

if [ "$(id -u)" -ne 0 ]; then
    echo "ERROR: This installer must be run as root (use sudo or run as root user)."
    echo "Try './setup.sh --help' for more information."
    exit 1
fi

if [ "$SSH_SETUP_ONLY" = true ]; then
    if [ ! -d /opt/fil ]; then
        echo "ERROR: /opt/fil does not exist - run ./setup.sh without --ssh-setup first."
        echo "Try './setup.sh --help' for more information."
        exit 1
    fi
    if [ ! -x /opt/fil/sbin/sshd ]; then
        echo "ERROR: /opt/fil/sbin/sshd does not exist or is not executable."
        echo "Your /opt/fil installation may be incomplete or corrupted."
        echo "Try './setup.sh --help' for more information."
        exit 1
    fi
else
    if [ -e /opt/fil ]; then
        echo "ERROR: /opt/fil already exists!"
        echo "Please remove or move it before running this installer:"
        echo "  rm -rf /opt/fil"
        echo "    or"
        echo "  mv /opt/fil /opt/fil.backup"
        echo
        echo "If you only want to re-run SSH/SELinux/systemd setup against an existing"
        echo "/opt/fil installation, use './setup.sh --ssh-setup' instead."
        echo "Try './setup.sh --help' for more information."
        exit 1
    fi

    echo "This installer will:"
    if [ ! -d /opt ]; then
        echo "  - Create /opt directory (doesn't currently exist)"
    fi
    echo "  - Extract fil.tar.xz to /opt, creating /opt/fil (requires about 1.5 GB)"
    echo

    if [ "$UNATTENDED" = false ]; then
        echo "Type YES (in all caps) to proceed with installation, or anything else to abort:"
        read -r response

        if [ "$response" != "YES" ]; then
            echo "Installation aborted."
            exit 1
        fi

        if [ "$ARCH" != x86_64 ]; then
            echo
            echo "The $ARCH version of the /opt/fil distribution is still experimental!"
            echo "Are you really sure? Type YES (in all caps) to proceed:"

            read -r response
            
            if [ "$response" != "YES" ]; then
                echo "Installation aborted."
                exit 1
            fi
        fi
    fi

    echo
    echo "Extracting fil.tar.xz to /opt..."

    if [ ! -f fil.tar.xz ]; then
        echo "ERROR: fil.tar.xz not found in current directory."
        echo "Try './setup.sh --help' for more information."
        exit 1
    fi

    if [ ! -d /opt ]; then
        echo "Creating /opt directory..."
        mkdir -p /opt
    fi

    INSTALLER_DIR=$(pwd)
    cd /opt
    tar -xf "$INSTALLER_DIR/fil.tar.xz"
fi

echo
echo "Checking if SELinux labels are needed..."
echo

# Tracks whether the Installation Complete section should suggest using
# /opt/fil/sbin/sshd under systemd, and whether the systemd setup phase
# below should even attempt to run. Default false; the SELinux block sets
# it to true when (a) SELinux is not active at all, or (b) every label
# rule succeeded.
SSHD_SELINUX_OK=false
SSHD_SSH_OK=true

set +e

# SELinux labeling for /opt/fil binaries and libraries
# ====================================================
# We use semanage to register persistent file context entries and
# restorecon to apply them. Labels survive future restorecon runs and full
# SELinux relabels because they live in the policy database.

# --- SELinux helpers ---

# Return the SELinux context of $1 (following symlinks). Prints "?" or
# empty if the file has no security context.
selinux_label_of() {
    stat -L -c '%C' "$1" 2>/dev/null
}

# Extract the type field from a label like 'user:role:type:level' or
# 'user:role:type'. Prints the type on stdout. Returns 1 if the label is
# empty / a sentinel like "?" / "(null)" / "(unknown)".
#
# The function body is wrapped in (...) so it runs in its own subshell,
# meaning intermediate assignments never leak even if a future caller
# forgets to use command substitution.
selinux_type_of_label() (
    case "$1" in
        ""|"?"|"(null)"|"(unknown)") return 1 ;;
    esac
    remainder="${1#*:}"
    remainder="${remainder#*:}"
    printf '%s\n' "${remainder%%:*}"
)

# Register a persistent SELinux file context with semanage. Treats
# "already defined" / "already exists" / "conflicts with existing" as
# success since semanage -a is otherwise not idempotent.
# Args: type, semanage path/regex, description (for messages).
#
# The semanage call is run under LC_ALL=C so that the message-matching
# below works on systems with localized output. The match patterns are
# the literal phrases semanage prints (with quoted spaces) rather than
# broad "*already*" substrings, so unrelated errors aren't swallowed.
#
# Note on variable names: shell has no per-function scope, so locals
# leak to callers. Each helper that may be called by another helper uses
# names prefixed by the helper's role (e.g. register_*) so that callers
# can freely use their own names without collision.
selinux_register_context() {
    register_type=$1
    register_path=$2
    register_description=$3
    register_error=$(LC_ALL=C semanage fcontext -a -t "$register_type" "$register_path" 2>&1)
    register_return_code=$?
    if [ "$register_return_code" != 0 ]; then
        case "$register_error" in
            *"already defined"*|*"already exists"*|*"conflicts with existing"*)
                register_return_code=0
                ;;
        esac
    fi
    if [ "$register_return_code" != 0 ]; then
        echo "WARNING: semanage failed for $register_description:"
        echo "    $register_error"
        return 1
    fi
    return 0
}

# Validate that $1 (system reference) has SELinux type $2 (expected). If
# not, print a warning naming $3 (target description) and return 1.
# Returns 0 only if the reference is present, labeled, and has the
# expected type.
selinux_validate_ref_type() {
    validate_reference=$1
    validate_expected_type=$2
    validate_description=$3
    if [ -z "$validate_reference" ]; then
        echo "WARNING: No system reference found for $validate_description - cannot"
        echo "determine the expected SELinux type. Skipping persistent label."
        return 1
    fi
    if [ ! -e "$validate_reference" ] && [ ! -h "$validate_reference" ]; then
        echo "WARNING: System reference $validate_reference does not exist - cannot"
        echo "determine the expected SELinux type for $validate_description. Skipping"
        echo "persistent label."
        return 1
    fi
    validate_reference_label=$(selinux_label_of "$validate_reference")
    if ! validate_actual_type=$(selinux_type_of_label "$validate_reference_label"); then
        echo "WARNING: $validate_reference has no SELinux label ('$validate_reference_label')"
        echo "- cannot determine the expected type for $validate_description. Skipping"
        echo "persistent label."
        return 1
    fi
    if [ "$validate_actual_type" != "$validate_expected_type" ]; then
        echo "WARNING: $validate_reference has SELinux type '$validate_actual_type'"
        echo "(this installer expects '$validate_expected_type'). The SELinux policy on"
        echo "this system does not appear to be one this installer recognizes. Skipping"
        echo "persistent label for $validate_description. You can apply the label"
        echo "manually if you know what type to use:"
        echo "    semanage fcontext -a -t '<your_type>' '$validate_reference'"
        echo "    restorecon -v <path-or-dir-here>"
        return 1
    fi
    return 0
}

# Apply persistent SELinux label for a single file target.
# Args:
#   $1 description (for messages)
#   $2 system reference path (used to read the expected label)
#   $3 expected SELinux type (sanity-checked against the reference)
#   $4 semanage path/regex (where the rule is registered)
#   $5 target file (where restorecon is run)
selinux_label_file() {
    file_description=$1
    file_reference=$2
    file_expected_type=$3
    file_semanage_path=$4
    file_target=$5
    if [ ! -e "$file_target" ]; then
        echo "WARNING: $file_target does not exist - skipping $file_description."
        return 1
    fi
    selinux_validate_ref_type "$file_reference" "$file_expected_type" "$file_description" \
        || return 1
    file_reference_label=$(selinux_label_of "$file_reference")
    file_current_label=$(selinux_label_of "$file_target")
    if [ "$file_current_label" = "$file_reference_label" ]; then
        # Already correctly labeled; still register persistence so the
        # label survives a future restorecon or relabel.
        selinux_register_context "$file_expected_type" "$file_semanage_path" "$file_description" \
            || return 1
        echo "$file_description already has SELinux label '$file_reference_label'" \
             "(no change needed)."
        return 0
    fi
    selinux_register_context "$file_expected_type" "$file_semanage_path" "$file_description" \
        || return 1
    file_restorecon_error=$(restorecon -v "$file_target" 2>&1)
    file_restorecon_rc=$?
    if [ "$file_restorecon_rc" != 0 ]; then
        echo "WARNING: restorecon failed for $file_description:"
        echo "    $file_restorecon_error"
        return 1
    fi
    echo "Applied persistent SELinux label '$file_reference_label' to $file_description."
    return 0
}

# Apply persistent SELinux label recursively for a directory. Same args
# as selinux_label_file but the final arg is the directory; restorecon
# is run with -R. No per-file idempotency fast-path; semanage and
# restorecon are themselves idempotent.
selinux_label_recursive() {
    dir_description=$1
    dir_reference=$2
    dir_expected_type=$3
    dir_semanage_path=$4
    dir_target=$5
    if [ ! -d "$dir_target" ]; then
        echo "WARNING: $dir_target does not exist - skipping $dir_description."
        return 1
    fi
    selinux_validate_ref_type "$dir_reference" "$dir_expected_type" "$dir_description" \
        || return 1
    selinux_register_context "$dir_expected_type" "$dir_semanage_path" "$dir_description" \
        || return 1
    dir_restorecon_error=$(restorecon -R -v "$dir_target" 2>&1)
    dir_restorecon_rc=$?
    if [ "$dir_restorecon_rc" != 0 ]; then
        echo "WARNING: restorecon -R failed for $dir_description:"
        echo "    $dir_restorecon_error"
        return 1
    fi
    # restorecon -v prints a line per relabel; we don't try to infer
    # "nothing changed" from empty output because other policy rules in
    # the recursive walk can also produce output unrelated to ours.
    echo "Applied or verified persistent SELinux label '$dir_expected_type' for $dir_description."
    return 0
}

# --- SELinux main block ---

# Detect whether SELinux is loaded and active on this kernel. Prefer
# selinuxenabled when available because it is the canonical "is SELinux
# in effect" check; fall back to reading /sys/fs/selinux/enforce
# directly so we still work on systems where libselinux-utils is not
# installed but the kernel does have SELinux mounted.
SELINUX_KERNEL_ACTIVE=false
SELINUX_ENFORCING=unknown
if command -v selinuxenabled >/dev/null 2>&1; then
    if selinuxenabled 2>/dev/null; then
        SELINUX_KERNEL_ACTIVE=true
    fi
elif [ -d /sys/fs/selinux ] && [ -r /sys/fs/selinux/enforce ]; then
    SELINUX_KERNEL_ACTIVE=true
fi
if [ "$SELINUX_KERNEL_ACTIVE" = true ] && [ -r /sys/fs/selinux/enforce ]; then
    # Trim trailing whitespace/newline; some kernels emit a single byte,
    # some append a newline.
    enforce_state=$(tr -d '[:space:]' < /sys/fs/selinux/enforce 2>/dev/null)
    case "$enforce_state" in
        1) SELINUX_ENFORCING=true ;;
        0) SELINUX_ENFORCING=false ;;
    esac
fi

if [ "$SELINUX_KERNEL_ACTIVE" = false ]; then
    echo "SELinux is not active on this system - no SELinux labeling needed for"
    echo "/opt/fil."
    SSHD_SELINUX_OK=true
elif ! command -v semanage >/dev/null 2>&1 || ! command -v restorecon >/dev/null 2>&1; then
    echo "WARNING: SELinux is active on this system, but the persistent labeling"
    echo "tools (semanage and/or restorecon) are not available. The installer"
    echo "cannot label /opt/fil/sbin/sshd or the Fil-C runtime libraries"
    echo "automatically."
    echo
    echo "Install your distribution's SELinux user-space tools and re-run this"
    echo "step. On Rocky/RHEL/Fedora:"
    echo
    echo "    dnf install policycoreutils policycoreutils-python-utils"
    echo "    ./setup.sh --ssh-setup"
else
    # Probe for the canonical system path for each label reference. Use
    # both -e (file exists, follows symlinks) and -h (is a symlink, even
    # if dangling) so that broken-symlink references are surfaced by the
    # validator rather than silently skipped here.
    selinux_first_existing() {
        for candidate; do
            if [ -e "$candidate" ] || [ -h "$candidate" ]; then
                printf '%s\n' "$candidate"
                return 0
            fi
        done
        return 1
    }

    # All of these references are essential to SELinux labeling. The
    # systemd phase below does NOT use SYS_SSHD - it reads the actual
    # path the existing unit uses straight from systemctl. SYS_SSHD is
    # purely the reference for determining the sshd_exec_t label type.
    SYS_SSHD=$(selinux_first_existing \
        /usr/sbin/sshd \
        /usr/bin/sshd \
        /usr/libexec/openssh/sshd \
        /usr/lib/openssh/sshd \
        /sbin/sshd)

    SYS_CHKPWD=$(selinux_first_existing \
        /usr/sbin/unix_chkpwd \
        /sbin/unix_chkpwd)

    SYS_LOADER=$(selinux_first_existing \
        /lib64/ld-linux-x86-64.so.2 \
        /lib/x86_64-linux-gnu/ld-linux-x86-64.so.2 \
        /usr/lib64/ld-linux-x86-64.so.2 \
        /usr/lib/x86_64-linux-gnu/ld-linux-x86-64.so.2 \
        /lib/ld-linux-x86-64.so.2 \
        /lib64/ld-linux-aarch64.so.1 \
        /lib/aarch64-linux-gnu/ld-linux-aarch64.so.1 \
        /usr/lib64/ld-linux-aarch64.so.1 \
        /usr/lib/aarch64-linux-gnu/ld-linux-aarch64.so.1 \
        /lib/ld-linux-aarch64.so.1)

    # For lib_t we probe a list of widely-shipped libraries rather than
    # libc, because some distributions' SELinux policies use a more
    # specific type for libc itself (e.g. libc_so_t or ld_so_t) even
    # though ordinary shared libraries still get lib_t.
    SYS_LIB=$(selinux_first_existing \
        /lib64/libz.so.1 \
        /lib/x86_64-linux-gnu/libz.so.1 \
        /usr/lib64/libz.so.1 \
        /usr/lib/x86_64-linux-gnu/libz.so.1 \
        /lib64/libm.so.6 \
        /lib/x86_64-linux-gnu/libm.so.6 \
        /usr/lib64/libcrypt.so.1 \
        /usr/lib/x86_64-linux-gnu/libcrypt.so.1 \
        /lib/aarch64-linux-gnu/libz.so.1 \
        /usr/lib/aarch64-linux-gnu/libz.so.1 \
        /lib/aarch64-linux-gnu/libm.so.6 \
        /lib/aarch64-linux-gnu/libcrypt.so.1 \
        /usr/lib/aarch64-linux-gnu/libcrypt.so.1)

    # Tell the user what we found before we try to do anything, so a
    # missing reference is reported up-front instead of as one of N
    # buried per-rule warnings inside the labeling loop.
    echo "System reference paths for SELinux labels:"
    echo "  sshd binary:        ${SYS_SSHD:-NOT FOUND}"
    echo "  unix_chkpwd binary: ${SYS_CHKPWD:-NOT FOUND}"
    echo "  dynamic loader:     ${SYS_LOADER:-NOT FOUND}"
    echo "  shared library:     ${SYS_LIB:-NOT FOUND}"

    # All four references are essential. We cannot label the Fil-C
    # equivalents without knowing what type the system uses for the
    # corresponding role, and shipping the wrong type (or no type) is
    # not safer than refusing - sshd will simply fail to start under
    # systemd in confusing ways. SYS_CHKPWD looks "optional" because
    # it's only invoked from PAM password auth, but the Fil-C
    # /opt/fil/sbin/unix_chkpwd needs the right SELinux type in order
    # for the sshd_t domain to actually exec it; without that, PAM
    # auth from sshd fails on SELinux systems.
    selinux_refs_essential_missing=false
    if [ -z "$SYS_SSHD" ]; then
        selinux_refs_essential_missing=true
    fi
    if [ -z "$SYS_CHKPWD" ]; then
        selinux_refs_essential_missing=true
    fi
    if [ -z "$SYS_LOADER" ]; then
        selinux_refs_essential_missing=true
    fi
    if [ -z "$SYS_LIB" ]; then
        selinux_refs_essential_missing=true
    fi

    if [ "$selinux_refs_essential_missing" = true ]; then
        echo
        echo "WARNING: Essential SELinux reference paths could not be found"
        echo "(see NOT FOUND lines above). SELinux labeling for /opt/fil"
        echo "cannot proceed without them, so this step is being marked as"
        echo "failed. /opt/fil/sbin/sshd is unlikely to start under systemd"
        echo "until the labels are applied. After installing the missing"
        echo "packages (typically openssh for sshd, pam for unix_chkpwd,"
        echo "glibc for the loader, zlib/libz for the lib reference)"
        echo "retry with:"
        echo "    ./setup.sh --ssh-setup"
        # SSHD_SELINUX_OK stays false; the systemd block will see this
        # and skip itself.
    else
        echo
        echo "Applying persistent SELinux labels for /opt/fil binaries and libraries..."

        selinux_attempts_succeeded=0
        selinux_attempts_failed=0

        # Run one rule. Updates the counters above and returns 0 on success.
        selinux_run_rule() {
            if "$@"; then
                selinux_attempts_succeeded=$((selinux_attempts_succeeded + 1))
                return 0
            else
                selinux_attempts_failed=$((selinux_attempts_failed + 1))
                return 1
            fi
        }

        # /opt/fil/sbin/sshd -> sshd_exec_t.
        selinux_run_rule selinux_label_file \
            "/opt/fil/sbin/sshd" \
            "$SYS_SSHD" \
            sshd_exec_t \
            "/opt/fil/sbin/sshd" \
            "/opt/fil/sbin/sshd"

        # /opt/fil/sbin/unix_chkpwd -> chkpwd_exec_t. Needed for PAM password
        # checking when sshd runs in its sandboxed domain. SYS_CHKPWD is
        # guaranteed non-empty here because it was validated as essential
        # above; if the Fil-C target itself is somehow missing from the
        # extracted tarball the rule is skipped (a clean install will
        # never hit this branch).
        if [ -e /opt/fil/sbin/unix_chkpwd ]; then
            selinux_run_rule selinux_label_file \
                "/opt/fil/sbin/unix_chkpwd" \
                "$SYS_CHKPWD" \
                chkpwd_exec_t \
                "/opt/fil/sbin/unix_chkpwd" \
                "/opt/fil/sbin/unix_chkpwd"
        fi

        # Library rule MUST be registered BEFORE the loader rule. libselinux's
        # selabel_lookup_common walks file_contexts.local from end to
        # beginning, returning the first matching entry. Whichever rule is
        # registered LAST is checked FIRST. We want the loader-specific rule
        # to win for the loader file, so we register the broad library rule
        # first and the literal-path loader rule second.

        # /opt/fil/lib/*.so* -> lib_t (recursive).
        selinux_run_rule selinux_label_recursive \
            "/opt/fil/lib shared libraries" \
            "$SYS_LIB" \
            lib_t \
            '/opt/fil/lib/.+\.so(\..+)?' \
            "/opt/fil/lib"

        # /opt/fil/lib/ld-fil1-$ARCH.so -> ld_so_t. Registered after the
        # library rule (see comment above) so that semanage's most-recent
        # entry wins for the loader file at restorecon time. The loader's
        # name depends on the machine architecture (build_opt.sh names it
        # ld-fil1-`uname -m`.so, e.g. ld-fil1-x86_64.so on x86_64 or
        # ld-fil1-aarch64.so on aarch64).
        filc_loader="/opt/fil/lib/ld-fil1-$ARCH.so"
        selinux_run_rule selinux_label_file \
            "$filc_loader (loader)" \
            "$SYS_LOADER" \
            ld_so_t \
            "/opt/fil/lib/ld-fil1-$ARCH\.so" \
            "$filc_loader"

        selinux_attempts_total=$((selinux_attempts_succeeded + selinux_attempts_failed))

        if [ "$selinux_attempts_failed" = 0 ]; then
            SSHD_SELINUX_OK=true
            echo "SELinux labeling complete ($selinux_attempts_succeeded rules applied" \
                 "or already in place)."
        else
            echo
            echo "WARNING: $selinux_attempts_failed of $selinux_attempts_total SELinux label"
            echo "rules could not be applied (see warnings above)."
            if [ "$SELINUX_ENFORCING" = false ]; then
                echo "SELinux is in permissive mode on this system, so /opt/fil/sbin/sshd"
                echo "may still run but will produce denials in the audit log."
            else
                echo "/opt/fil/sbin/sshd is unlikely to work correctly under systemd until"
                echo "the failing rules are resolved. After fixing the underlying issue"
                echo "(often: installing missing user-space tools, or matching your"
                echo "distribution's policy types), retry with:"
                echo "    ./setup.sh --ssh-setup"
            fi
        fi
    fi
fi

set -e
echo
echo "Checking SSH configuration..."
echo

# --- Post-quantum host key helpers -------------------------------------------
#
# The Fil-C OpenSSH build generates two post-quantum (ML-DSA) host key
# types when `/opt/fil/bin/ssh-keygen -A` runs:
#
#   mldsa44-ed25519  ->  /etc/ssh/ssh_host_mldsa44_ed25519_key{,.pub}
#   mldsa87-p384     ->  /etc/ssh/ssh_host_mldsa87_p384_key{,.pub}
#
# What sshd does with those keys depends on sshd_config:
#
#   - With no explicit HostKey directive, sshd loads every standard host
#     key file, including both ML-DSA pairs. Explicit HostKey lines
#     REPLACE that default list, so the ML-DSA keys are only loaded when
#     the directive names them.
#   - sshd only offers algorithms for keys it actually loaded, filtered
#     through the (effective) HostKeyAlgorithms option. That option is
#     first-match-wins, and its default is the same list the client
#     proposes: ssh-mldsa44-ed25519 is in it (first, in fact), and so is
#     ssh-mldsa87-p384 (second, right after the ML-DSA-44 entries).
#     Upstream OpenSSH first shipped ssh-mldsa87-p384 disabled by default
#     (master commit fc6f2653, "Not yet enabled by default") and enabled
#     it in the default proposal shortly afterwards (master commit
#     acb35033, 2026-12-07, after interop success reports from RuSSH and
#     AsyncSSH); this build matches that current upstream state.
#
# Net effect: with the ML-DSA keys present and no sshd_config changes,
# post-quantum-capable clients negotiate ssh-mldsa44-ed25519 by default
# and can negotiate ssh-mldsa87-p384 on request without any server-side
# opt-in.
#
# The key path variables use parameter defaults so that the detection
# logic can also be exercised against a sandbox directory by tests.

PQ_MLDSA44_KEY=${PQ_MLDSA44_KEY:-/etc/ssh/ssh_host_mldsa44_ed25519_key}
PQ_MLDSA44_PUB=${PQ_MLDSA44_PUB:-/etc/ssh/ssh_host_mldsa44_ed25519_key.pub}
PQ_MLDSA87_KEY=${PQ_MLDSA87_KEY:-/etc/ssh/ssh_host_mldsa87_p384_key}
PQ_MLDSA87_PUB=${PQ_MLDSA87_PUB:-/etc/ssh/ssh_host_mldsa87_p384_key.pub}

# Marker lines written around every block this installer appends to
# sshd_config (see append_filc_managed_block below).
PQ_BLOCK_BEGIN='# BEGIN FIL-C OPTFIL MANAGED BLOCK'
PQ_BLOCK_END='# END FIL-C OPTFIL MANAGED BLOCK'

# Post-quantum state. The unknown defaults below are pre-refinement
# sentinels: every consumer of these variables first checks PQ_CFG_FOUND
# and reports "not checked" or an explicit unknown caveat (the one
# genuinely unknowable case: the config file was missing or unreadable,
# so the scan could not run) instead of printing the raw values. The
# detection and status functions refine the rest to true/false and
# yes/no. PQ_CFG_FOUND doubles as "did the post-quantum check run":
# unknown means it did not, true/false reflect the config file that was
# seen at the time of the check. compute_pq_status never leaves
# PQ44_LOADED/PQ87_LOADED/PQ44_OFFERED/PQ87_OFFERED unknown, and it
# computes OFFERED as "loaded AND enabled by the effective
# HostKeyAlgorithms value", because an unloaded key cannot be offered.
PQ_CFG_FOUND=unknown
PQ_HAS_MATCH=false          # any uncommented Match line (main or included)
PQ_HAS_HKA=false            # any uncommented (non-managed) HostKeyAlgorithms line
PQ_HKA_FIRST_FILE=""        # file of the first (unmanaged) HostKeyAlgorithms line
PQ_HKA_FIRST_LINE=0         # line number of that line
PQ_HKA_FIRST_VALUE=""       # value of that line
PQ_MANAGED_HKA_VALUE=""     # first HostKeyAlgorithms value inside a managed block
PQ_USER_HK_PATHS=""         # HostKey paths outside managed blocks and outside
                            # Match scope (the lines sshd treats as global)
PQ_ALL_HK_PATHS=""          # all global HostKey paths (managed + unmanaged,
                            # Match scope excluded)
PQ_MATCH_GLOBAL_KEYWORDS=false # a HostKey or HostKeyAlgorithms line was found
                               # inside Match scope. Real sshd refuses to load
                               # such a configuration at startup (both keywords
                               # are SSHCFG_GLOBAL: "Directive 'HostKey' is not
                               # allowed within a Match block", exit 255), so
                               # the configuration is invalid and every
                               # load/offer claim below is only meaningful once
                               # the offending directive is removed. The first
                               # offender (in parse order, the one sshd would
                               # fatal on) is recorded in PQ_MGK_FILE,
                               # PQ_MGK_LINE, and PQ_MGK_KEYWORD.
PQ_MGK_FILE=""
PQ_MGK_LINE=0
PQ_MGK_KEYWORD=""
PQ_MANAGED_BLOCK_PRESENT=false # any managed block marker seen in the config
PQ44_PRESENT=false
PQ87_PRESENT=false
PQ44_LOADED=unknown
PQ87_LOADED=unknown
PQ44_OFFERED=unknown
PQ87_OFFERED=unknown
PQ_WROTE_CONFIG=false       # appended a managed block during this run
PQ_REVERTED=false           # restored the backup after a failed sshd -t
PQ_CONFIG_BACKUP=""         # backup taken this run (empty = none)

# Decide whether a HostKeyAlgorithms list value enables a given algorithm.
# sshd_config(5) accepts four list forms:
#
#   "a,b"    the list replaces the compiled-in default
#   "+a,b"   the listed algorithms are added to the default list
#   "-a,b"   the listed algorithms are removed from the default list
#   "^a,b"   the listed patterns are placed at the HEAD of the default
#            list (the default is otherwise preserved)
#
# The +/-/^ forms are only special as the first character of the whole
# value. The rest of the grammar is stricter than a free pattern list
# (verified against the deployed /opt/fil/sbin/sshd and servconf.c): a
# value NOT starting with '-'/'+'/'^' is a plain list that servconf.c's
# parse_pubkey_algos validates with sshkey_names_valid2, so its
# comma-separated tokens must each be a key-type name (or a '*'/'?'
# pattern that matches a key type). A '+' or '-' token in the middle of
# such a list is not a key name and makes the WHOLE value invalid: sshd
# fatals with "Bad key types '<value>'" and exit 255 (both
# "HostKeyAlgorithms *,-ssh-mldsa87-p384" and
# "ssh-ed25519,+ssh-mldsa87-p384" refuse to load; there is no per-token
# +/- handling inside a plain list). A value starting with '+' or '^'
# validates the remainder the same way. The '-' (remove-from-default)
# form is the exception: it skips the parse-time validation and is
# assembled by kex_assemble_names' match_filter_denylist, which
# genuinely accepts '*'/'?' pattern tokens and '!' vetoes.
#
# The '^' form is kex_assemble_names' head-of-default case: it builds
# "listed-patterns,default" (kex_names_cat(list + 1, def)), so the
# default list survives untouched behind the listed patterns and every
# default algorithm stays enabled (empirically: with all five host keys
# loaded, "HostKeyAlgorithms ^ssh-mldsa87-p384" leaves sshd offering
# ssh-mldsa87-p384 at the head AND ssh-mldsa44-ed25519 from the default
# part). Enablement-wise it behaves exactly like '+', so it is handled
# as an add here.
#
# A '!' token inside a plain/'+'/'^' value passes servconf.c's
# parse-time wildcard check (sshkey_names_valid2 accepts a token that
# negatively matches a key type) but is rejected by kex_assemble_names
# when assemble_algorithms() assembles the list ("negated matches are
# not supported there"), so sshd fatals with "assemble_algorithms:
# hostkeyalgorithms: invalid argument" and exit 255 for those values
# too. Only the remove form honors '!' vetoes.
#
# This approximates sshd's pattern semantics for values sshd accepts:
# each token is pattern-matched against the algorithm name via case
# patterns (case patterns are not subject to pathname expansion, so '*'
# and '?' keep their pattern-list meaning here), and a '!'-prefixed
# token whose pattern matches vetoes the algorithm (a reading real sshd
# only implements for the remove form; see above). For the values real
# sshd rejects (mid-list '+'/'-' tokens, '!' in a plain/'+'/'^' list),
# the verdicts below are DELIBERATE LENIENCY: hka_value_enables never
# rejects configuration text, so it still answers for such values (the
# mid-list '-' read as a dead pattern, the '!' honored as a veto), and
# any such configuration fails the installer's final "sshd -t" gate
# with the real fatal quoted above (the managed-block write path then
# restores the backup). The old exact-token behavior falls out of this:
# a token like ssh-mldsa44-ed25519-cert does not match the algorithm
# ssh-mldsa44-ed25519. The verdicts are:
#
#   replace: enabled iff a positive pattern matches and no '!' pattern
#            matches (an all-negation list enables nothing)
#   add:     enabled iff the algorithm is in the compiled-in default
#            list (both ML-DSA types are, post acb35033) or a positive
#            pattern matches without a matching veto; the default part
#            of the list is untouched, so an appended veto cannot remove
#            a default entry (the '^' form shares this verdict)
#   remove:  enabled iff the algorithm is in the compiled-in default
#            list and the removal list does not pattern-match it
#            (a removal list can only remove; a vetoed pattern in it
#            removes nothing, i.e. "-*,!ssh-mldsa87-p384" keeps
#            ssh-mldsa87-p384 but removes the other default entries)
#
# Prints nothing; returns 0 if the algorithm is enabled and non-zero if
# not. Always call this in a conditional context (under set -e a bare
# non-zero return would abort the script).
hka_value_enables() {
    hka_value=$1
    hka_alg=$2
    case "$hka_alg" in
        ssh-mldsa44-ed25519|ssh-mldsa87-p384) hka_in_default=true ;;
        *) hka_in_default=false ;;
    esac
    case "$hka_value" in
        -*) hka_mode=remove
            hka_list=${hka_value#-} ;;
        +*|^*) hka_mode=add
            hka_list=${hka_value#[+^]} ;;
        *) hka_mode=replace
            hka_list=$hka_value ;;
    esac
    # Split the pattern list into tokens with globbing disabled: a token
    # like '*' must stay a pattern, not expand against the working
    # directory. Restore the caller's glob state afterwards (the POSIX
    # save/restore idiom - only leave globbing off if the caller already
    # had it off).
    case $- in
        *f*) hka_glob_was_off=true ;;
        *) hka_glob_was_off=false ;;
    esac
    set -f
    hka_saved_ifs=$IFS
    IFS=,
    set -- $hka_list
    IFS=$hka_saved_ifs
    if [ "$hka_glob_was_off" = false ]; then
        set +f
    fi
    # Match each token as an sshd pattern-list item: an unquoted token
    # in a case pattern keeps its '*'/'?' meaning, and '!' makes the
    # token a veto instead of a positive pattern.
    hka_member=false
    hka_vetoed=false
    for hka_token in "$@"; do
        case "$hka_token" in
            '!'*)
                # The unquoted expansion is the point: the token is an
                # sshd pattern ('*'/'?' must glob), not a literal.
                # shellcheck disable=SC2254
                case "$hka_alg" in
                    ${hka_token#'!'}) hka_vetoed=true ;;
                esac
                ;;
            *)
                # shellcheck disable=SC2254
                case "$hka_alg" in
                    $hka_token) hka_member=true ;;
                esac
                ;;
        esac
    done
    case "$hka_mode" in
        replace) [ "$hka_member" = true ] && [ "$hka_vetoed" = false ] ;;
        add)     { [ "$hka_member" = true ] && [ "$hka_vetoed" = false ]; } \
                     || [ "$hka_in_default" = true ] ;;
        remove)  [ "$hka_in_default" = true ] \
                     && { [ "$hka_member" = false ] || [ "$hka_vetoed" = true ]; } ;;
    esac
}

# Report whether a HostKeyAlgorithms value is written in a grammar that
# real sshd rejects, i.e. whether the verdicts hka_value_enables gives
# for it are the deliberate-leniency reading rather than behavior a
# loaded sshd would exhibit. True when the value is NOT in the remove
# ('-') form and its token list contains a '!' token anywhere, or a
# token other than the first one starting with '+' or '-'. Real sshd
# fatals on such values (exit 255): "Bad key types '<value>'" for the
# mid-list '+'/'-' tokens and "assemble_algorithms: hostkeyalgorithms:
# invalid argument" for a '!' token - see the hka_value_enables header
# comment. The remove form is never suspicious: that form genuinely
# accepts pattern tokens and '!' vetoes (match_filter_denylist). Prints
# nothing; returns 0 if the value is suspicious and non-zero if not.
# Always call this in a conditional context (see hka_value_enables).
hka_value_suspicious() {
    hka_susp_value=$1
    case "$hka_susp_value" in
        -*) return 1 ;;
        +*|^*) hka_susp_list=${hka_susp_value#[+^]} ;;
        *) hka_susp_list=$hka_susp_value ;;
    esac
    # Split the token list the same way hka_value_enables does, with
    # globbing disabled so a token like '*' stays a pattern.
    case $- in
        *f*) hka_susp_glob_was_off=true ;;
        *) hka_susp_glob_was_off=false ;;
    esac
    set -f
    hka_susp_saved_ifs=$IFS
    IFS=,
    # Intentional unquoted IFS=, split, exactly as in hka_value_enables
    # above.
    # shellcheck disable=SC2086
    set -- $hka_susp_list
    IFS=$hka_susp_saved_ifs
    if [ "$hka_susp_glob_was_off" = false ]; then
        set +f
    fi
    hka_susp_index=0
    for hka_susp_token in "$@"; do
        hka_susp_index=$((hka_susp_index + 1))
        case "$hka_susp_token" in
            '!'*)
                # A '!' veto is only real grammar inside a removal list.
                return 0 ;;
            +*|'-'*)
                # A '+'/'-' token is a list form only as the first
                # character of the whole value (stripped above);
                # anywhere else it makes the whole value invalid.
                if [ "$hka_susp_index" -gt 1 ]; then
                    return 0
                fi ;;
        esac
    done
    return 1
}

# Print an example edit that adds algorithm $2 to an existing
# HostKeyAlgorithms value $1 (the first-match line sshd honors). Removal
# lists cannot be extended, so they get a different suggestion.
pq_print_hka_suggestion() {
    pq_existing_value=$1
    pq_new_alg=$2
    case "$pq_existing_value" in
        -*)
            echo "    HostKeyAlgorithms <explicit list that includes $pq_new_alg>"
            echo "    (the current value is a removal list, which cannot be extended;"
            echo "    rewrite it as an explicit list that includes $pq_new_alg - see"
            echo "    sshd_config(5) for the +/- list syntax)"
            ;;
        *)
            echo "    HostKeyAlgorithms ${pq_existing_value},${pq_new_alg}"
            ;;
    esac
}

# Scan one sshd_config file line by line for the directives that matter
# to the post-quantum host keys. $1 is the file to scan; $2 ("true"/
# "false") controls whether Include directives are followed (one level
# only - files found through an Include are not scanned for their own
# Includes). $3 ("true"/"false", default "false") is the Match-scope
# state the scan starts in: a nested scan reached through an Include
# inherits the Match scope of the Include directive. Results accumulate
# in the PQ_* detection variables. Lines between the Fil-C managed block
# markers count as managed.
#
# Match scope follows the load-time semantics of real sshd (servconf.c),
# which is what decides whether the ML-DSA host keys load:
#
#   - A Match line whose single criterion is "all" (case-insensitive,
#     alone - match_cfg_line returns 1 for it and rejects "all" combined
#     with other criteria) closes conditional scope: at the startup parse
#     that decides host-key loading, active starts at 1 and "Match all"
#     keeps it there, so the lines after it are global. It is the
#     canonical idiom for ending a conditional section. Any other
#     criteria opens conditional scope; a bare "Match" (which real sshd
#     rejects outright) is treated as conditional too, conservatively.
#
#   - HostKey and HostKeyAlgorithms are SSHCFG_GLOBAL keywords: real sshd
#     REFUSES to load a configuration that sets either inside a Match
#     block, exiting 255 with "Directive 'HostKey' is not allowed within
#     a Match block" (process_server_config_line_depth fatals when
#     *activep == 0 at the startup parse; verified with the vendored
#     Fil-C OpenSSH binary). Such lines are therefore neither global
#     settings nor effective conditional ones: they are excluded from
#     every global detection here and the whole configuration is flagged
#     invalid via PQ_MATCH_GLOBAL_KEYWORDS, with the first offending
#     directive (the one sshd would fatal on, in parse order) recorded
#     in PQ_MGK_FILE/PQ_MGK_LINE/PQ_MGK_KEYWORD - quoting the keyword as
#     written, exactly like the real fatal message does.
#
#   - Includes: real servconf.c saves the containing file's Match state
#     around each included file ("Don't let included files clobber the
#     containing file's Match state": oactive = *activep before the
#     parse, *activep = oactive after it) and parses the included file
#     through that same active pointer, so the included contents INHERIT
#     the scope at the Include point and the enclosing file continues
#     with exactly the scope it had before the Include. This scan does
#     the same: the nested scan is passed the current pq_in_match, and
#     the saved value is restored after the recursion - a Match line
#     inside an included file never leaks out into the containing file's
#     scan, and the enclosing scope does not leak in after the include's
#     own Match handling. This kills the classic sshd_config.d drop-in
#     false alarm: a drop-in whose only Match line is "Match User bob"
#     leaves the rest of the main file global, so HostKey lines after
#     the Include are global and the ML-DSA keys load.
#
#   - A scan that starts inside Match scope (an Include reached from a
#     Match block) never leaves it: servconf.c parses such an include
#     with SSHCFG_NEVERMATCH, under which *every* Match line - including
#     "Match all" - leaves active at 0 for the rest of that file
#     (empirically: "Match all" followed by HostKey inside a
#     Match-scoped include is fatal, not global). pq_nevermatch below is
#     derived from the scope the scan starts in, which also makes every
#     include reached from within such a scan nevermatch, matching the
#     oactive recomputation in servconf.c.
#
# The managed-block state is deliberately different: it is saved and
# restored around the Include recursion and a nested scan starts
# managed-fresh, because managed markers are a Fil-C installer convention
# that only ever appear appended at the end of the main file in
# Match-free configurations, so an included file never legitimately
# opens or continues one. PQ_HAS_MATCH is still set for any Match line
# (main or included), so the edit-refusal behavior is unaffected.
#
# Globbing discipline: the main per-line tokenization (`set --
# $pq_trimmed`) must not pathname-expand directive arguments - a HostKey
# value containing '*' stays a literal path, like sshd's non-globbing
# HostKey handling - so globbing is disabled for the whole scan, saved
# and restored at the boundaries like hka_value_enables does, and
# re-enabled ONLY around the include-pattern iteration, where pathname
# expansion is load-bearing (sshd globs Include patterns).
pq_scan_file() {
    pq_file=$1
    pq_allow_includes=$2
    pq_in_managed=false
    # Include save/restore model: inherit the caller's Match scope (the
    # top-level scan from detect_sshd_config_pq passes no third argument
    # and starts outside Match scope). See the header comment.
    pq_in_match=${3:-false}
    # A scan entered inside Match scope is a servconf.c SSHCFG_NEVERMATCH
    # parse: no Match line inside it, not even "Match all", can restore
    # global scope for the rest of this file.
    if [ "$pq_in_match" = true ]; then
        pq_nevermatch=true
    else
        pq_nevermatch=false
    fi
    # Globbing off for the main tokenization, restored at exit (the POSIX
    # save/restore idiom - only left off if the caller already had it
    # off). pq_glob_was_off is saved and restored around the Include
    # recursion like the other per-file state, because the nested scan
    # sets it for its own restore.
    case $- in
        *f*) pq_glob_was_off=true ;;
        *) pq_glob_was_off=false ;;
    esac
    set -f
    pq_line_no=0
    while IFS= read -r pq_line || [ -n "$pq_line" ]; do
        pq_line_no=$((pq_line_no + 1))
        # Strip leading whitespace; sshd_config keywords may be indented.
        pq_trimmed=${pq_line#"${pq_line%%[![:space:]]*}"}
        case "$pq_trimmed" in
            ''|'#'*)
                # Blank or comment line - but watch for the managed block
                # markers, which are themselves comments.
                case "$pq_trimmed" in
                    "$PQ_BLOCK_BEGIN"*)
                        pq_in_managed=true
                        PQ_MANAGED_BLOCK_PRESENT=true
                        ;;
                    "$PQ_BLOCK_END"*)
                        pq_in_managed=false
                        ;;
                esac
                continue
                ;;
        esac
        # Split the line into words. sshd_config also accepts a
        # Keyword=value spelling, so peel that off first when present.
        # Globbing is off here: a token like '*' must stay a literal
        # directive argument, not expand against the working directory.
        set -- $pq_trimmed
        if [ $# -eq 0 ]; then
            continue
        fi
        pq_eq_value_set=false
        case "$1" in
            *=*)
                pq_keyword=${1%%=*}
                pq_value=${1#*=}
                if [ -n "$pq_value" ]; then
                    pq_eq_value_set=true
                elif [ $# -ge 2 ]; then
                    pq_value=$2
                fi
                ;;
            *)
                pq_keyword=$1
                if [ $# -ge 2 ]; then
                    pq_value=$2
                else
                    pq_value=""
                fi
                ;;
        esac
        # Remember the keyword as written: sshd's Match-block fatal
        # quotes the spelling from the configuration file.
        case "$1" in
            *=*) pq_keyword_raw=${1%%=*} ;;
            *) pq_keyword_raw=$1 ;;
        esac
        pq_keyword=$(printf '%s\n' "$pq_keyword" | tr '[:upper:]' '[:lower:]')
        case "$pq_keyword" in
            hostkey)
                # HostKey is an SSHCFG_GLOBAL keyword: inside Match scope
                # real sshd refuses to load the configuration at all
                # ("Directive 'HostKey' is not allowed within a Match
                # block"). Flag the configuration invalid and keep the
                # line out of every global detection: it is neither a
                # global setting nor an effective conditional one.
                if [ "$pq_in_match" = true ]; then
                    PQ_MATCH_GLOBAL_KEYWORDS=true
                    if [ -z "$PQ_MGK_FILE" ]; then
                        PQ_MGK_FILE=$pq_file
                        PQ_MGK_LINE=$pq_line_no
                        PQ_MGK_KEYWORD=$pq_keyword_raw
                    fi
                elif [ -n "$pq_value" ]; then
                    PQ_ALL_HK_PATHS="$PQ_ALL_HK_PATHS $pq_value"
                    if [ "$pq_in_managed" = false ]; then
                        PQ_USER_HK_PATHS="$PQ_USER_HK_PATHS $pq_value"
                    fi
                fi
                ;;
            hostkeyalgorithms)
                # Same Match-block rule as for HostKey above: real sshd
                # exits 255 with "Directive 'HostKeyAlgorithms' is not
                # allowed within a Match block".
                if [ "$pq_in_match" = true ]; then
                    PQ_MATCH_GLOBAL_KEYWORDS=true
                    if [ -z "$PQ_MGK_FILE" ]; then
                        PQ_MGK_FILE=$pq_file
                        PQ_MGK_LINE=$pq_line_no
                        PQ_MGK_KEYWORD=$pq_keyword_raw
                    fi
                elif [ -n "$pq_value" ]; then
                    if [ "$pq_in_managed" = true ]; then
                        if [ -z "$PQ_MANAGED_HKA_VALUE" ]; then
                            PQ_MANAGED_HKA_VALUE=$pq_value
                        fi
                    elif [ "$PQ_HAS_HKA" = false ]; then
                        PQ_HAS_HKA=true
                        PQ_HKA_FIRST_FILE=$pq_file
                        PQ_HKA_FIRST_LINE=$pq_line_no
                        PQ_HKA_FIRST_VALUE=$pq_value
                    fi
                fi
                ;;
            match)
                PQ_HAS_MATCH=true
                # Collect the criteria tokens: everything after the
                # keyword, with comment tokens ending the list (sshd
                # splits Match criteria with terminate-on-comment). The
                # Keyword=value spelling supplies the first criterion
                # inline; any value copied from $2 stays a plain token.
                if [ "$pq_eq_value_set" = true ]; then
                    shift
                    set -- "$pq_value" "$@"
                else
                    shift
                fi
                pq_match_all=true
                pq_saw_crit=false
                for pq_crit_tok in "$@"; do
                    case "$pq_crit_tok" in
                        '#'*) continue ;;
                    esac
                    pq_saw_crit=true
                    pq_crit_lc=$(printf '%s\n' "$pq_crit_tok" \
                        | tr '[:upper:]' '[:lower:]')
                    if [ "$pq_crit_lc" != "all" ]; then
                        pq_match_all=false
                    fi
                done
                if [ "$pq_saw_crit" = false ]; then
                    # A bare "Match" line - real sshd rejects it
                    # outright; treat it as conditional scope
                    # (conservative).
                    pq_match_all=false
                fi
                if [ "$pq_nevermatch" = true ]; then
                    # SSHCFG_NEVERMATCH parse: no Match line, not even
                    # "Match all", restores global scope in this file.
                    pq_in_match=true
                elif [ "$pq_match_all" = true ]; then
                    # "Match all" closes conditional scope - the
                    # canonical idiom for ending a Match section.
                    pq_in_match=false
                else
                    # Any other criteria opens conditional scope.
                    pq_in_match=true
                fi
                ;;
            include)
                if [ "$pq_allow_includes" = true ]; then
                    # Follow the Include at this point, one level deep.
                    # Relative patterns are relative to /etc/ssh, the
                    # directory of the main configuration file. The
                    # Keyword=value spelling supplies the first pattern
                    # inline; the remaining tokens (if any) follow.
                    pq_inc_patterns=""
                    if [ "$pq_eq_value_set" = true ]; then
                        pq_inc_patterns=$pq_value
                    fi
                    if [ $# -ge 2 ]; then
                        shift
                        for pq_inc_tok in "$@"; do
                            case "$pq_inc_tok" in
                                '#'*) continue ;;
                            esac
                            if [ -n "$pq_inc_patterns" ]; then
                                pq_inc_patterns="$pq_inc_patterns $pq_inc_tok"
                            else
                                pq_inc_patterns=$pq_inc_tok
                            fi
                        done
                    fi
                    if [ -n "$pq_inc_patterns" ]; then
                        # Pathname expansion is load-bearing exactly
                        # here (sshd globs Include patterns), so it is
                        # re-enabled for this iteration and switched
                        # back off afterwards.
                        set +f
                        for pq_inc_pattern in $pq_inc_patterns; do
                            case "$pq_inc_pattern" in
                                /*) ;;
                                *) pq_inc_pattern="/etc/ssh/$pq_inc_pattern" ;;
                            esac
                            for pq_inc_file in $pq_inc_pattern; do
                                if [ -f "$pq_inc_file" ] \
                                       && [ -r "$pq_inc_file" ]; then
                                    # The nested scan overwrites this
                                    # function's scan state, so save and
                                    # restore the per-file state around
                                    # the call. Managed-block state is
                                    # saved and restored, and the nested
                                    # scan starts managed-fresh (see the
                                    # header comment). Match scope is
                                    # saved and restored too, following
                                    # servconf.c: the nested scan is
                                    # passed the CURRENT pq_in_match (its
                                    # contents inherit the scope at the
                                    # Include point), and the saved value
                                    # is restored afterwards so a Match
                                    # line inside the included file never
                                    # leaks out into the containing
                                    # file's scan and the enclosing scope
                                    # does not leak in after the
                                    # include's own Match handling.
                                    pq_saved_file=$pq_file
                                    pq_saved_allow=$pq_allow_includes
                                    pq_saved_line=$pq_line_no
                                    pq_saved_managed=$pq_in_managed
                                    pq_saved_match=$pq_in_match
                                    pq_saved_glob=$pq_glob_was_off
                                    pq_scan_file "$pq_inc_file" false \
                                        "$pq_in_match"
                                    pq_file=$pq_saved_file
                                    pq_allow_includes=$pq_saved_allow
                                    pq_line_no=$pq_saved_line
                                    pq_in_managed=$pq_saved_managed
                                    pq_in_match=$pq_saved_match
                                    pq_glob_was_off=$pq_saved_glob
                                fi
                            done
                        done
                        set -f
                    fi
                fi
                ;;
        esac
    done < "$pq_file"
    # Restore the caller's glob state (only left off if the caller
    # already had it off).
    if [ "$pq_glob_was_off" = false ]; then
        set +f
    fi
    return 0
}

# Re-derive all post-quantum detection state from /etc/ssh/sshd_config
# (or the file named by $1) plus one level of Include'd files. Safe to
# call repeatedly; each call re-reads the files, so call it again after
# anything that may have changed them.
detect_sshd_config_pq() {
    PQ_CFG_FOUND=false
    PQ_HAS_MATCH=false
    PQ_HAS_HKA=false
    PQ_HKA_FIRST_FILE=""
    PQ_HKA_FIRST_LINE=0
    PQ_HKA_FIRST_VALUE=""
    PQ_MANAGED_HKA_VALUE=""
    PQ_USER_HK_PATHS=""
    PQ_ALL_HK_PATHS=""
    PQ_MANAGED_BLOCK_PRESENT=false
    PQ_MATCH_GLOBAL_KEYWORDS=false
    PQ_MGK_FILE=""
    PQ_MGK_LINE=0
    PQ_MGK_KEYWORD=""
    if [ ! -f "${1:-/etc/ssh/sshd_config}" ] \
           || [ ! -r "${1:-/etc/ssh/sshd_config}" ]; then
        return 0
    fi
    PQ_CFG_FOUND=true
    pq_scan_file "${1:-/etc/ssh/sshd_config}" true
    return 0
}

# Compute the effective post-quantum status from the detection state (see
# detect_sshd_config_pq) and the host key files on disk. Sets the
# PQ44_*/PQ87_* reporting variables.
#
# When PQ_MATCH_GLOBAL_KEYWORDS is true the configuration is invalid -
# real sshd refuses to load it at startup - and the PQ44_*/PQ87_* values
# computed here describe what the remaining (global) directives would do
# once the offending Match-scoped HostKey/HostKeyAlgorithms directives
# are removed or relocated. The reporting layers print the fatal warning
# and suppress the PQ-specific advice while the flag is set, so nothing
# here needs re-deriving.
compute_pq_status() {
    if [ -f "$PQ_MLDSA44_KEY" ] && [ -f "$PQ_MLDSA44_PUB" ]; then
        PQ44_PRESENT=true
    else
        PQ44_PRESENT=false
    fi
    if [ -f "$PQ_MLDSA87_KEY" ] && [ -f "$PQ_MLDSA87_PUB" ]; then
        PQ87_PRESENT=true
    else
        PQ87_PRESENT=false
    fi

    pq44_named=false
    case "$PQ_ALL_HK_PATHS" in
        *" $PQ_MLDSA44_KEY"*) pq44_named=true ;;
    esac
    pq87_named=false
    case "$PQ_ALL_HK_PATHS" in
        *" $PQ_MLDSA87_KEY"*) pq87_named=true ;;
    esac

    # With no HostKey directive at all, sshd loads every standard host
    # key file, including both ML-DSA pairs.
    if [ "$PQ44_PRESENT" = true ]; then
        if [ -z "$PQ_ALL_HK_PATHS" ] || [ "$pq44_named" = true ]; then
            PQ44_LOADED=yes
        else
            PQ44_LOADED=no
        fi
    else
        PQ44_LOADED=no
    fi
    if [ "$PQ87_PRESENT" = true ]; then
        if [ -z "$PQ_ALL_HK_PATHS" ] || [ "$pq87_named" = true ]; then
            PQ87_LOADED=yes
        else
            PQ87_LOADED=no
        fi
    else
        PQ87_LOADED=no
    fi

    # The effective HostKeyAlgorithms value: sshd_config is
    # first-match-wins and Include processing happens where the Include
    # directive appears, so the first (unmanaged) HostKeyAlgorithms line
    # wins; a managed block line only matters when no other line set the
    # option.
    if [ "$PQ_HAS_HKA" = true ]; then
        pq_effective_hka=$PQ_HKA_FIRST_VALUE
    elif [ -n "$PQ_MANAGED_HKA_VALUE" ]; then
        pq_effective_hka=$PQ_MANAGED_HKA_VALUE
    else
        pq_effective_hka=""
    fi

    if [ "$PQ44_LOADED" = yes ]; then
        if [ -z "$pq_effective_hka" ] \
               || hka_value_enables "$pq_effective_hka" ssh-mldsa44-ed25519; then
            PQ44_OFFERED=yes
        else
            PQ44_OFFERED=no
        fi
    else
        PQ44_OFFERED=no
    fi
    if [ "$PQ87_LOADED" = yes ]; then
        if [ -z "$pq_effective_hka" ] \
               || hka_value_enables "$pq_effective_hka" ssh-mldsa87-p384; then
            PQ87_OFFERED=yes
        else
            PQ87_OFFERED=no
        fi
    else
        PQ87_OFFERED=no
    fi
    return 0
}

# Append a Fil-C managed block to /etc/ssh/sshd_config. $1 is a short
# description for the messages; the remaining arguments are the directive
# lines to write. A timestamped backup of sshd_config is taken before the
# first write of this run (at most one backup per run). Returns 0 if the
# block was written. The caller is responsible for validating the result
# with `sshd -t` and restoring PQ_CONFIG_BACKUP if validation fails.
append_filc_managed_block() {
    pq_block_desc=$1
    shift
    if [ -z "$PQ_CONFIG_BACKUP" ]; then
        PQ_CONFIG_BACKUP="/etc/ssh/sshd_config.fil-c-backup-$(date +%Y%m%d-%H%M%S)"
        if ! cp -p /etc/ssh/sshd_config "$PQ_CONFIG_BACKUP"; then
            echo "WARNING: Could not create the backup copy $PQ_CONFIG_BACKUP -"
            echo "leaving /etc/ssh/sshd_config unmodified."
            PQ_CONFIG_BACKUP=""
            return 1
        fi
        echo "Backed up /etc/ssh/sshd_config to $PQ_CONFIG_BACKUP"
    fi
    {
        printf '%s\n' \
            "$PQ_BLOCK_BEGIN - added by optfil setup.sh $(date '+%Y-%m-%d %H:%M:%S')"
        for pq_block_line in "$@"; do
            printf '%s\n' "$pq_block_line"
        done
        printf '%s\n' "$PQ_BLOCK_END"
    } >> /etc/ssh/sshd_config || {
        echo "WARNING: Failed to append the managed block to /etc/ssh/sshd_config."
        return 1
    }
    PQ_WROTE_CONFIG=true
    echo "Appended the managed block ($pq_block_desc) to /etc/ssh/sshd_config:"
    tail -n $((2 + $#)) /etc/ssh/sshd_config | sed 's/^/    /'
    return 0
}
# --- End post-quantum host key helpers ---------------------------------------

# Phase 1: Detection
# ==================

# Temporarily disable exit-on-error for detection phase
set +e

# Check if /etc/ssh exists and is writable
SSH_DIR_OK=false
if [ -d /etc/ssh ]; then
    if [ -w /etc/ssh ]; then
        SSH_DIR_OK=true
    fi
elif mkdir -p /etc/ssh 2>/dev/null; then
    SSH_DIR_OK=true
fi

# Re-enable exit-on-error
set -e

if [ "$SSH_DIR_OK" = false ]; then
    echo "WARNING: Cannot create or write to /etc/ssh directory."
    echo "Skipping SSH configuration setup."
    echo "You may need to configure SSH manually."
    echo "After fixing the issue you can retry with: ./setup.sh --ssh-setup"
    echo
    SSHD_SSH_OK=false
else
    # Check for required files
    MISSING_FILES=""

    # Check config files
    if [ ! -f /etc/ssh/ssh_config ]; then
        MISSING_FILES="$MISSING_FILES ssh_config"
    fi
    if [ ! -f /etc/ssh/sshd_config ]; then
        MISSING_FILES="$MISSING_FILES sshd_config"
    fi
    if [ ! -f /etc/ssh/moduli ]; then
        MISSING_FILES="$MISSING_FILES moduli"
    fi

    # Check key files
    MISSING_KEYS=false
    if [ ! -f /etc/ssh/ssh_host_rsa_key ] \
           || [ ! -f /etc/ssh/ssh_host_rsa_key.pub ] \
           || [ ! -f /etc/ssh/ssh_host_ecdsa_key ] \
           || [ ! -f /etc/ssh/ssh_host_ecdsa_key.pub ] \
           || [ ! -f /etc/ssh/ssh_host_ed25519_key ] \
           || [ ! -f /etc/ssh/ssh_host_ed25519_key.pub ] \
           || [ ! -f /etc/ssh/ssh_host_mldsa44_ed25519_key ] \
           || [ ! -f /etc/ssh/ssh_host_mldsa44_ed25519_key.pub ] \
           || [ ! -f /etc/ssh/ssh_host_mldsa87_p384_key ] \
           || [ ! -f /etc/ssh/ssh_host_mldsa87_p384_key.pub ]; then
        MISSING_KEYS=true
    fi

    # Check sshd user and group
    MISSING_SSHD_USER=false
    MISSING_SSHD_GROUP=false
    if ! id sshd > /dev/null 2>&1; then
        MISSING_SSHD_USER=true

        # We only care about there being a sshd group if we're going to be creating a sshd user.
        if ! getent group sshd > /dev/null 2>&1; then
            MISSING_SSHD_GROUP=true
        fi
    fi

    # Check host key permissions
    KEYS_TO_FIX=""
    KEYS_WITH_BAD_PERMS=""
    for keyfile in /etc/ssh/ssh_host_*_key; do
        # Skip if file doesn't exist or ends in .pub
        [ -f "$keyfile" ] || continue
        case "$keyfile" in
            *.pub) continue ;;
        esac

        # Get file permissions and group
        if [ -f "$keyfile" ]; then
            mode=$(stat -c '%a' "$keyfile" 2>/dev/null || stat -f '%a' "$keyfile" 2>/dev/null)
            group=$(stat -c '%G' "$keyfile" 2>/dev/null || stat -f '%Sg' "$keyfile" 2>/dev/null)

            if [ "$mode" != "600" ]; then
                if [ "$mode" = "640" ] && [ "$group" = "ssh_keys" ]; then
                    # Red Hat quirk - safe to fix
                    KEYS_TO_FIX="$KEYS_TO_FIX $keyfile"
                else
                    # Unknown permission issue - warn but don't fix
                    KEYS_WITH_BAD_PERMS="$KEYS_WITH_BAD_PERMS $keyfile"
                fi
            fi
        fi
    done

    # Phase 1b: Post-quantum host key detection
    # ==========================================
    #
    # Parse sshd_config (plus one level of Include'd files) for the
    # directives that determine how sshd handles the post-quantum (ML-DSA)
    # host keys. Phase 4 below re-runs the detection after the action
    # section, since that section may copy a fresh sshd_config into place
    # or generate missing keys; detecting here as well keeps the state
    # available even if the setup below is declined.
    detect_sshd_config_pq

    # Phase 2: Reporting and Prompting
    # =================================

    if [ -z "$MISSING_FILES" ] && [ "$MISSING_KEYS" = false ] \
           && [ "$MISSING_SSHD_USER" = false ] && [ "$MISSING_SSHD_GROUP" = false ] \
           && [ -z "$KEYS_TO_FIX" ] && [ -z "$KEYS_WITH_BAD_PERMS" ]; then
        # Everything is ready
        echo "Found complete SSH configuration in /etc/ssh:"
        echo "  - Configuration files (ssh_config, sshd_config, moduli)"
        echo "  - Host keys (RSA, ECDSA, ED25519, MLDSA44-ED25519, MLDSA87-P384)"
        echo "  - sshd privilege separation user"
        echo "  - Host key permissions are correct (mode 0600)"
        echo "No SSH setup needed."
    else
        # Something is missing - report what we'll do
        echo "SSH configuration needs setup. The following will be created:"
        echo

        if [ -n "$MISSING_FILES" ]; then
            echo "  Configuration files (will copy from /opt/fil/share/examples/ssh/):"
            for file in $MISSING_FILES; do
                echo "    - /etc/ssh/$file"
            done
        fi

        if [ "$MISSING_KEYS" = true ]; then
            echo "  Host keys (will generate with /opt/fil/bin/ssh-keygen -A):"
            echo "    - /etc/ssh/ssh_host_rsa_key{,.pub}"
            echo "    - /etc/ssh/ssh_host_ecdsa_key{,.pub}"
            echo "    - /etc/ssh/ssh_host_ed25519_key{,.pub}"
            echo "    - /etc/ssh/ssh_host_mldsa44_ed25519_key{,.pub}"
            echo "    - /etc/ssh/ssh_host_mldsa87_p384_key{,.pub}"
        fi

        if [ "$MISSING_SSHD_GROUP" = true ]; then
            echo "  - sshd privilege separation group"
        fi

        if [ "$MISSING_SSHD_USER" = true ]; then
            echo "  - sshd privilege separation user"
        fi

        if [ -n "$KEYS_TO_FIX" ]; then
            echo
            echo "  Host key permissions (will fix Red Hat quirk - changing mode to 0600):"
            echo "    The following keys are currently mode 0640 with group ssh_keys."
            echo "    This is an old Red Hat configuration that has been tested and works"
            echo "    fine with mode 0600. Changing to 0600 is more secure and compatible."
            for keyfile in $KEYS_TO_FIX; do
                echo "    - $keyfile"
            done
        fi

        if [ -n "$KEYS_WITH_BAD_PERMS" ]; then
            echo
            echo "  WARNING: Host keys with unexpected permissions (will NOT modify):"
            echo "    The following keys do not have mode 0600 and do not match the known"
            echo "    Red Hat pattern (0640 with group ssh_keys). You should manually change"
            echo "    these to mode 0600 if you want sshd to accept them:"
            for keyfile in $KEYS_WITH_BAD_PERMS; do
                mode=$(stat -c '%a' "$keyfile" 2>/dev/null || stat -f '%a' "$keyfile" 2>/dev/null)
                group=$(stat -c '%G' "$keyfile" 2>/dev/null || stat -f '%Sg' "$keyfile" 2>/dev/null)
                echo "    - $keyfile (mode $mode, group $group)"
            done
        fi

        echo

        if [ "$UNATTENDED" = false ]; then
            echo "Type YES (in all caps) to proceed with SSH setup, or anything else to skip."
            echo "(You can always re-run SSH setup later with: ./setup.sh --ssh-setup)"
            read -r ssh_response
        elif [ "$FULL_SETUP" = true ]; then
            ssh_response=YES
        else
            ssh_response=NO
            echo "Skipping SSH setup (--unattended without --full-setup)."
            echo "You can run SSH setup later with: ./setup.sh --ssh-setup"
        fi

        # Phase 3: Action
        # ================

        if [ "$ssh_response" = "YES" ]; then
            echo
            echo "Setting up SSH configuration..."

            # Disable exit-on-error for this section - we want to report errors but continue
            set +e

            # Copy missing config files
            if [ -n "$MISSING_FILES" ]; then
                echo "Copying configuration files..."
                for file in $MISSING_FILES; do
                    cp_err=$(cp -v "/opt/fil/share/examples/ssh/$file" "/etc/ssh/$file" 2>&1)
                    if [ $? = 0 ]; then
                        echo "  Copied /etc/ssh/$file"
                    else
                        echo "  WARNING: Failed to copy $file: $cp_err"
                        SSHD_SSH_OK=false
                    fi
                done
            fi

            # Ensure the sshd privilege separation home directory exists. sshd
            # may fail at runtime if /opt/fil/var/lib/sshd is missing. The
            # mode is 0711 to match the convention OpenSSH expects for its
            # privsep chroot (some OpenSSH versions refuse to start if the
            # privsep home is unexpectedly group/world writable).
            if [ ! -d /opt/fil/var/lib/sshd ]; then
                mkdir_err=$(mkdir -p /opt/fil/var/lib/sshd 2>&1)
                if [ $? = 0 ]; then
                    chmod 0711 /opt/fil/var/lib/sshd 2>/dev/null
                    echo "Created /opt/fil/var/lib/sshd (sshd privilege separation home)"
                else
                    echo "WARNING: Failed to create /opt/fil/var/lib/sshd: $mkdir_err"
                    SSHD_SSH_OK=false
                fi
            fi

            # Generate missing keys
            if [ "$MISSING_KEYS" = true ]; then
                echo "Generating SSH host keys..."
                keygen_err=$(/opt/fil/bin/ssh-keygen -A 2>&1)
                if [ $? = 0 ]; then
                    echo "  Host keys generated successfully"
                else
                    echo "  WARNING: Failed to generate some host keys: $keygen_err"
                    SSHD_SSH_OK=false
                fi
            fi

            # Create sshd group if needed. Track success so we do not try to
            # create the sshd user with a -g sshd that does not exist.
            SSHD_GROUP_OK=true
            if [ "$MISSING_SSHD_GROUP" = true ]; then
                groupadd_err=$(groupadd sshd 2>&1)
                if [ $? = 0 ]; then
                    echo "Created sshd group"
                else
                    echo "WARNING: Failed to create sshd group: $groupadd_err"
                    SSHD_GROUP_OK=false
                    SSHD_SSH_OK=false
                fi
            fi

            # Create sshd user if needed
            if [ "$MISSING_SSHD_USER" = true ]; then
                if [ "$SSHD_GROUP_OK" = false ]; then
                    echo "WARNING: Skipping sshd user creation - sshd group is missing."
                    SSHD_SSH_OK=false
                else
                    useradd_err=$(useradd -c 'sshd PrivSep' \
                            -d /opt/fil/var/lib/sshd \
                            -g sshd \
                            -s /bin/false \
                            sshd 2>&1)
                    if [ $? = 0 ]; then
                        echo "Created sshd privilege separation user"
                    else
                        echo "WARNING: Failed to create sshd user: $useradd_err"
                        SSHD_SSH_OK=false
                    fi
                fi
            fi

            # Fix host key permissions
            if [ -n "$KEYS_TO_FIX" ]; then
                echo "Fixing host key permissions..."
                for keyfile in $KEYS_TO_FIX; do
                    chmod_err=$(chmod 0600 "$keyfile" 2>&1)
                    if [ $? = 0 ]; then
                        echo "  Changed $keyfile to mode 0600"
                    else
                        echo "  WARNING: Failed to change permissions on $keyfile: $chmod_err"
                        SSHD_SSH_OK=false
                    fi
                done
            fi

            # Display warning about unfixable permissions
            if [ -n "$KEYS_WITH_BAD_PERMS" ]; then
                echo
                echo "WARNING: Some host keys have unexpected permissions that were not modified."
                echo "Please manually fix the following keys by running:"
                for keyfile in $KEYS_WITH_BAD_PERMS; do
                    echo "  chmod 0600 $keyfile"
                done
            fi

            # Re-enable exit-on-error
            set -e

            echo "SSH setup complete."
        else
            echo "Skipping SSH setup."
            echo "You can re-run SSH setup later with: ./setup.sh --ssh-setup"
            SSHD_SSH_OK=false
        fi
    fi

    # Phase 4: Post-quantum (ML-DSA) host key configuration
    # =======================================================
    #
    # The ML-DSA host key files were ensured above (they are part of the
    # standard `ssh-keygen -A` set). What sshd does with them depends on
    # sshd_config, so re-run the detection - the action section above may
    # have copied a fresh sshd_config into place - and report the
    # effective post-quantum status. This runs regardless of whether the
    # setup above was accepted, because the two situations it handles are
    # pure sshd_config concerns:
    #
    #   1. Explicit HostKey lines that do not name the ML-DSA key files:
    #      sshd never loads the post-quantum keys at all. Offer to append
    #      the two HostKey lines in a managed block - conservatively,
    #      like every other system-modifying prompt in this installer:
    #      the interactive prompt requires typing YES in all caps, so
    #      doing nothing is the default (without the lines, post-quantum
    #      host keys cannot work, but editing someone's sshd_config on a
    #      hunch is worse than making them ask for it).
    #   2. An explicit HostKeyAlgorithms line that does not enable
    #      ssh-mldsa87-p384: the algorithm is in the default proposal
    #      lists on both ends now, so only such a line can disable it;
    #      report the exact hand edit instead of touching the file.
    #
    # Every edit is written as a managed block appended to sshd_config,
    # preceded by a timestamped backup of the file, and validated with
    # `sshd -t`; a failed validation restores the backup.

    detect_sshd_config_pq
    compute_pq_status

    echo
    echo "Checking post-quantum (ML-DSA) host key support..."
    echo
    echo "Post-quantum host key status:"
    if [ "$PQ_CFG_FOUND" = true ]; then
        if [ "$PQ44_PRESENT" = true ]; then
            echo "  - ML-DSA-44 + Ed25519 host key present: $PQ_MLDSA44_KEY"
        else
            echo "  - ML-DSA-44 + Ed25519 host key: MISSING ($PQ_MLDSA44_KEY)"
        fi
        if [ "$PQ87_PRESENT" = true ]; then
            echo "  - ML-DSA-87 + P-384 host key present: $PQ_MLDSA87_KEY"
        else
            echo "  - ML-DSA-87 + P-384 host key: MISSING ($PQ_MLDSA87_KEY)"
        fi
        echo "  - sshd loads the ML-DSA-44 + Ed25519 key: $PQ44_LOADED"
        echo "  - sshd loads the ML-DSA-87 + P-384 key: $PQ87_LOADED"
        echo "  - PQ-capable clients negotiate ssh-mldsa44-ed25519 by default: $PQ44_OFFERED"
        echo "  - ssh-mldsa87-p384 offered by default: $PQ87_OFFERED"
        if [ "$PQ44_PRESENT" = false ] || [ "$PQ87_PRESENT" = false ]; then
            echo "  - Missing post-quantum host keys can be generated with:"
            echo "      /opt/fil/bin/ssh-keygen -A"
        fi
        if [ "$PQ_MANAGED_BLOCK_PRESENT" = true ]; then
            echo "  - sshd_config contains Fil-C managed block(s) appended by a previous"
            echo "    run of this installer (delimited by '$PQ_BLOCK_BEGIN' /"
            echo "    '$PQ_BLOCK_END' comment markers)"
        fi
        if [ "$PQ_MATCH_GLOBAL_KEYWORDS" = true ]; then
            echo "  - FATAL: sshd will refuse to load this configuration at startup: a"
            echo "    HostKey or HostKeyAlgorithms directive inside a Match block is not"
            echo "    allowed, and sshd exits with \"Directive '$PQ_MGK_KEYWORD' is not"
            echo "    allowed within a Match block\" (first at $PQ_MGK_FILE line"
            echo "    $PQ_MGK_LINE). sshd will not start at all until that directive is"
            echo "    removed or moved into the global (pre-Match) part of the file;"
            echo "    until then, the load and offer status above only describes what"
            echo "    the remaining global directives would do."
        fi
    else
        echo "  - /etc/ssh/sshd_config does not exist, so the post-quantum host key"
        echo "    algorithm configuration could not be checked. sshd will not start"
        echo "    until a configuration file exists; once one does, re-run:"
        echo "      ./setup.sh --ssh-setup"
    fi
    echo "  After installation, verify the negotiated host key with:"
    echo "    /opt/fil/bin/ssh -v localhost 2>&1 | grep 'Server host key'"

    # Case 1: explicit HostKey lines that would hide the ML-DSA keys.
    if [ "$PQ_CFG_FOUND" = true ] && [ "$PQ44_PRESENT" = true ] \
           && [ "$PQ87_PRESENT" = true ] && [ -n "$PQ_USER_HK_PATHS" ] \
           && [ "$PQ_MATCH_GLOBAL_KEYWORDS" = false ]; then
        pq44_named=false
        case "$PQ_ALL_HK_PATHS" in
            *" $PQ_MLDSA44_KEY"*) pq44_named=true ;;
        esac
        pq87_named=false
        case "$PQ_ALL_HK_PATHS" in
            *" $PQ_MLDSA87_KEY"*) pq87_named=true ;;
        esac
        if [ "$pq44_named" = false ] || [ "$pq87_named" = false ]; then
            # Which of the two post-quantum keys is missing? Report and
            # act on the missing one(s) only: Case 1 fires on the unnamed
            # key(s), so claiming that "none of them name" the ML-DSA
            # keys would be false when exactly one of the two is named.
            if [ "$pq44_named" = false ] && [ "$pq87_named" = false ]; then
                echo
                echo "Your sshd_config sets explicit HostKey lines, but none of them name the"
                echo "post-quantum (ML-DSA) host keys (neither ML-DSA-44 + Ed25519 nor"
                echo "ML-DSA-87 + P-384). HostKey lines replace the default key"
                echo "list, so with the current configuration sshd will never load or offer"
                echo "the post-quantum host keys even though they exist in /etc/ssh."
            elif [ "$pq44_named" = false ]; then
                echo
                echo "Your sshd_config sets explicit HostKey lines that name the ML-DSA-87 +"
                echo "P-384 post-quantum host key, but not the ML-DSA-44 + Ed25519 one"
                echo "($PQ_MLDSA44_KEY). HostKey lines replace the default key list, so"
                echo "with the current configuration sshd will never load or offer the"
                echo "ML-DSA-44 + Ed25519 key even though it exists in /etc/ssh."
            else
                echo
                echo "Your sshd_config sets explicit HostKey lines that name the ML-DSA-44 +"
                echo "Ed25519 post-quantum host key, but not the ML-DSA-87 + P-384 one"
                echo "($PQ_MLDSA87_KEY). HostKey lines replace the default key list, so"
                echo "with the current configuration sshd will never load or offer the"
                echo "ML-DSA-87 + P-384 key even though it exists in /etc/ssh."
            fi
            echo
            if [ "$PQ_HAS_MATCH" = true ]; then
                echo "WARNING: sshd_config (or a file it includes) contains a Match block,"
                echo "so the installer will NOT edit it - lines appended at the end of the"
                echo "file would become conditional on that Match block. To fix this by"
                echo "hand, add the following lines BEFORE the first Match block:"
                if [ "$pq44_named" = false ]; then
                    echo "    HostKey $PQ_MLDSA44_KEY"
                fi
                if [ "$pq87_named" = false ]; then
                    echo "    HostKey $PQ_MLDSA87_KEY"
                fi
            elif [ ! -w /etc/ssh/sshd_config ]; then
                echo "WARNING: /etc/ssh/sshd_config is not writable, so the installer will"
                echo "NOT edit it. To fix this by hand, add the following lines to it:"
                if [ "$pq44_named" = false ]; then
                    echo "    HostKey $PQ_MLDSA44_KEY"
                fi
                if [ "$pq87_named" = false ]; then
                    echo "    HostKey $PQ_MLDSA87_KEY"
                fi
            else
                echo "The installer can append the following lines (in a managed block) to"
                echo "/etc/ssh/sshd_config, after taking a timestamped backup of the file:"
                if [ "$pq44_named" = false ]; then
                    echo "    HostKey $PQ_MLDSA44_KEY"
                fi
                if [ "$pq87_named" = false ]; then
                    echo "    HostKey $PQ_MLDSA87_KEY"
                fi
                echo
                echo "The managed block is appended at the end of the file and is delimited"
                echo "by '$PQ_BLOCK_BEGIN' / '$PQ_BLOCK_END' comment markers. The modified"
                echo "configuration is validated with 'sshd -t'; if validation fails, the"
                echo "pre-change file is restored from the backup."
                echo
                echo "To undo this later by hand, delete the managed block from the end of"
                echo "/etc/ssh/sshd_config (or copy the timestamped backup file,"
                echo "/etc/ssh/sshd_config.fil-c-backup-<timestamp>, back over sshd_config)."
                echo
                if [ "$UNATTENDED" = false ]; then
                    echo "Type YES (in all caps) to append the post-quantum HostKey lines to"
                    echo "sshd_config, or anything else to skip."
                    read -r pq_response
                    if [ "$pq_response" = "YES" ]; then
                        pq_append_hostkey=true
                    else
                        pq_append_hostkey=false
                    fi
                elif [ "$FULL_SETUP" = true ]; then
                    pq_append_hostkey=true
                    echo "Auto-accepting (--unattended --full-setup)."
                else
                    pq_append_hostkey=false
                    echo "Not appending the HostKey lines (--unattended without --full-setup)."
                fi
                if [ "$pq_append_hostkey" = true ]; then
                    # Append only the missing key line(s): the named
                    # post-quantum key is already loaded and appending it
                    # again would only add noise to the managed block.
                    if [ "$pq44_named" = false ] && [ "$pq87_named" = false ]; then
                        pq_append_ok=false
                        if append_filc_managed_block "post-quantum ML-DSA HostKey lines" \
                            "HostKey $PQ_MLDSA44_KEY" \
                            "HostKey $PQ_MLDSA87_KEY"; then
                            pq_append_ok=true
                        fi
                    elif [ "$pq44_named" = false ]; then
                        pq_append_ok=false
                        if append_filc_managed_block "post-quantum ML-DSA-44 HostKey line" \
                            "HostKey $PQ_MLDSA44_KEY"; then
                            pq_append_ok=true
                        fi
                    else
                        pq_append_ok=false
                        if append_filc_managed_block "post-quantum ML-DSA-87 HostKey line" \
                            "HostKey $PQ_MLDSA87_KEY"; then
                            pq_append_ok=true
                        fi
                    fi
                    if [ "$pq_append_ok" = true ]; then
                        # Re-derive the detection state so the reports
                        # below describe the configuration as it is now:
                        # with the appended HostKey lines, the missing
                        # post-quantum key(s) load even though the user's
                        # own HostKey lines still do not name them.
                        detect_sshd_config_pq
                        compute_pq_status
                        # sshd reads sshd_config only at startup, so a
                        # running sshd does not pick this change up on
                        # its own. The common installer path restarts the
                        # sshd systemd unit later in the run (or starts
                        # one), so only hint at a manual restart when no
                        # sshd unit is currently active.
                        pq_unit_active=false
                        if command -v systemctl >/dev/null 2>&1; then
                            for pq_unit in sshd.service ssh.service; do
                                if systemctl is-active "$pq_unit" >/dev/null 2>&1; then
                                    pq_unit_active=true
                                    break
                                fi
                            done
                        fi
                        if [ "$pq_unit_active" = false ]; then
                            echo
                            echo "NOTE: no sshd systemd unit is currently active, so the new"
                            echo "host key configuration takes effect the next time sshd starts."
                            echo "If an sshd is already running outside systemd, restart it for"
                            echo "this change to take effect."
                        fi
                    else
                        SSHD_SSH_OK=false
                    fi
                else
                    echo "Not appending. sshd will not load the missing post-quantum host"
                    echo "key(s) until the HostKey lines above are added to sshd_config by"
                    echo "hand."
                fi
            fi
        fi
    fi

    # Case 2: report the server-side state of ssh-mldsa87-p384. It is in
    # the default proposal lists on both ends (upstream enabled it after
    # interop testing), so no configuration is needed. Only a missing
    # host key, an unloaded host key (explicit global HostKey lines that
    # do not name it), or an explicit HostKeyAlgorithms line can leave it
    # unoffered, and then this prints guidance instead of touching the
    # file. The cases are checked in that order: if the ML-DSA-87 key
    # file does not exist, that is the whole story, and reporting the
    # Match or HostKeyAlgorithms notes on top of it would wrongly suggest
    # that some line is excluding the algorithm; likewise, if the file
    # exists but is not loaded, a HostKeyAlgorithms edit would be a no-op
    # (it cannot make sshd load a key file), so the HostKey remedy is
    # reported first. The invalid-configuration case (a HostKey or
    # HostKeyAlgorithms directive inside a Match block, which real sshd
    # rejects with a fatal error at startup) is checked after the
    # present/loaded cases and BEFORE the Match and HostKeyAlgorithms
    # cases: the Match case's "something must be excluding it" and the
    # HostKeyAlgorithms case's "that line is excluding it" are both wrong
    # for a configuration sshd refuses to load at all.
    if [ "$PQ_CFG_FOUND" = true ]; then
        if [ "$PQ87_OFFERED" = yes ] && [ "$PQ_MATCH_GLOBAL_KEYWORDS" = false ]; then
            echo
            echo "ssh-mldsa87-p384 is enabled in the server's host key algorithms"
            echo "- no change needed."
        elif [ "$PQ87_PRESENT" = false ]; then
            echo
            echo "ssh-mldsa87-p384 would be offered by default, but the ML-DSA-87 host"
            echo "key does not exist yet. Generate it with /opt/fil/bin/ssh-keygen -A"
            echo "(or re-run ./setup.sh --ssh-setup)."
        elif [ "$PQ87_LOADED" = no ]; then
            # The key file exists but sshd is not loading it, so no
            # HostKeyAlgorithms change can help: HostKeyAlgorithms filters
            # the algorithms of keys sshd has actually loaded and cannot
            # make sshd load a key file. Point at the real cause (global
            # HostKey lines that do not name the ML-DSA keys) and the real
            # remedy (HostKey lines outside any Match block), which the
            # installer offers to write safely on a re-run.
            echo
            echo "NOTE: the ML-DSA-87 host key file exists, but sshd is not loading it:"
            echo "sshd_config sets effective global HostKey lines, and none of them"
            echo "name $PQ_MLDSA87_KEY. Explicit HostKey lines replace the"
            echo "compiled-in default host key list, so keys they do not name are not"
            echo "loaded at all. HostKeyAlgorithms cannot make sshd load a key file,"
            echo "so a HostKeyAlgorithms change cannot enable ssh-mldsa87-p384 here."
            echo "The fix is to load the key, by adding the following lines OUTSIDE of"
            echo "any Match block:"
            echo "    HostKey $PQ_MLDSA44_KEY"
            echo "    HostKey $PQ_MLDSA87_KEY"
            echo
            echo "Re-running ./setup.sh --ssh-setup offers exactly this edit and does"
            echo "it safely: type YES at the HostKey-append prompt and the lines are"
            echo "appended in a managed block, after a timestamped backup of"
            echo "sshd_config is taken and with the result validated by 'sshd -t'."
            echo "Adding HostKey lines by hand REPLACES the compiled-in default host"
            echo "key list, so a hand edit must name the classical keys as well:"
            echo "    HostKey /etc/ssh/ssh_host_rsa_key"
            echo "    HostKey /etc/ssh/ssh_host_ecdsa_key"
            echo "    HostKey /etc/ssh/ssh_host_ed25519_key"
            if [ "$PQ_MATCH_GLOBAL_KEYWORDS" = true ]; then
                # The configuration is invalid on top of that, so the
                # re-run edit offer above will not happen until the fatal
                # problem is fixed (Case 1 suppresses its edit offer for
                # invalid configurations).
                echo
                echo "NOTE: fixing the HostKey lines is not enough by itself: this"
                echo "configuration also sets a HostKey or HostKeyAlgorithms directive"
                echo "inside a Match block, which sshd rejects at startup (see the"
                echo "fatal warning above). Remove or move that directive first, or"
                echo "sshd will not start at all."
            fi
        elif [ "$PQ_MATCH_GLOBAL_KEYWORDS" = true ]; then
            echo
            echo "NOTE: sshd will refuse to load this configuration at startup: a"
            echo "HostKey or HostKeyAlgorithms directive inside a Match block is not"
            echo "allowed and makes sshd exit with \"Directive '$PQ_MGK_KEYWORD' is not"
            echo "allowed within a Match block\" (first at $PQ_MGK_FILE line"
            echo "$PQ_MGK_LINE). Nothing about ssh-mldsa87-p384 is meaningful until"
            echo "that directive is removed or moved into the global (pre-Match) part"
            echo "of the configuration."
        elif [ "$PQ_HAS_MATCH" = true ] && [ "$PQ_HAS_HKA" = false ]; then
            # Defer to the HostKeyAlgorithms case below when a global
            # HostKeyAlgorithms line already exists: first-match-wins
            # excludes ssh-mldsa87-p384 regardless of where a Match block
            # sits, so suggesting a line "BEFORE the first Match block"
            # would be a no-op - only placing it before that line or
            # editing it works, which is what the HostKeyAlgorithms case
            # says.
            echo
            echo "NOTE: sshd_config (or a file it includes) contains a Match block, so the"
            echo "installer will NOT append a HostKeyAlgorithms line - it would become"
            echo "conditional on that Match block. ssh-mldsa87-p384 is in the compiled-in"
            echo "default list, so something must be excluding it; to re-enable it by"
            echo "hand, add the following line BEFORE the first Match block:"
            echo "    HostKeyAlgorithms +ssh-mldsa87-p384"
        elif [ "$PQ_HAS_HKA" = true ]; then
            echo
            echo "NOTE: sshd_config sets HostKeyAlgorithms at $PQ_HKA_FIRST_FILE:$PQ_HKA_FIRST_LINE."
            echo "The first HostKeyAlgorithms line wins, so a line appended at the end of"
            echo "the file would be dead; the installer will NOT edit the file. That line"
            echo "is excluding ssh-mldsa87-p384, which is otherwise in the default list."
            echo "To enable it, add it to that line's algorithm list, for example:"
            pq_print_hka_suggestion "$PQ_HKA_FIRST_VALUE" ssh-mldsa87-p384
            if hka_value_suspicious "$PQ_HKA_FIRST_VALUE"; then
                echo
                echo "CAVEAT: that value is written in a grammar real sshd rejects"
                echo "outright (a mid-list '+'/'-' token or a '!' outside a removal"
                echo "list), so sshd would refuse to load it. The exclusion verdict"
                echo "above is this scanner's lenient reading, and sshd -t will report"
                echo "the exact fatal error for the value as written."
            fi
        else
            echo
            echo "WARNING: ssh-mldsa87-p384 is in the compiled-in default host key"
            echo "algorithm list, but the current sshd_config leaves it unoffered in a"
            echo "way this installer does not recognize. Inspect /etc/ssh/sshd_config"
            echo "by hand; a line like the following re-enables it (add it before any"
            echo "Match block):"
            echo "    HostKeyAlgorithms +ssh-mldsa87-p384"
        fi
    fi

    # Case 3: an explicit HostKeyAlgorithms line that disables the default
    # post-quantum negotiation.
    if [ "$PQ_CFG_FOUND" = true ] && [ "$PQ_HAS_HKA" = true ] \
           && [ "$PQ44_PRESENT" = true ] \
           && ! hka_value_enables "$PQ_HKA_FIRST_VALUE" ssh-mldsa44-ed25519; then
        echo
        echo "WARNING: the HostKeyAlgorithms line at $PQ_HKA_FIRST_FILE:$PQ_HKA_FIRST_LINE"
        echo "does not enable ssh-mldsa44-ed25519. PQ-capable clients propose"
        echo "ssh-mldsa44-ed25519 first, but this server will not offer it, so the"
        echo "connection falls back to a classical (non-post-quantum) host key. To keep"
        echo "the default post-quantum negotiation, add ssh-mldsa44-ed25519 to that"
        echo "line's algorithm list, for example:"
        pq_print_hka_suggestion "$PQ_HKA_FIRST_VALUE" ssh-mldsa44-ed25519
    fi

    # Validate any changes made above. The managed-block writes are only
    # kept if /opt/fil/sbin/sshd accepts the resulting configuration;
    # otherwise the pre-change backup is restored.
    if [ "$PQ_WROTE_CONFIG" = true ]; then
        echo
        echo "Validating the modified sshd configuration (/opt/fil/sbin/sshd -t)..."
        if /opt/fil/sbin/sshd -t; then
            echo "sshd configuration with the post-quantum changes is valid."
            detect_sshd_config_pq
            compute_pq_status
        else
            echo
            echo "WARNING: sshd rejected the modified configuration."
            if [ -n "$PQ_CONFIG_BACKUP" ] && [ -f "$PQ_CONFIG_BACKUP" ]; then
                echo "Restoring the pre-change configuration from $PQ_CONFIG_BACKUP..."
                if cp -p "$PQ_CONFIG_BACKUP" /etc/ssh/sshd_config; then
                    PQ_REVERTED=true
                    echo "Restored /etc/ssh/sshd_config."
                    detect_sshd_config_pq
                    compute_pq_status
                    if /opt/fil/sbin/sshd -t; then
                        echo "The restored configuration validates (the problem was introduced"
                        echo "by the managed block added above)."
                    else
                        echo "WARNING: The restored configuration STILL fails sshd -t - the"
                        echo "problem predates this run. Inspect /etc/ssh/sshd_config by hand."
                        SSHD_SSH_OK=false
                    fi
                else
                    echo "CRITICAL WARNING: Could not restore /etc/ssh/sshd_config from"
                    echo "$PQ_CONFIG_BACKUP. Fix /etc/ssh/sshd_config by hand before"
                    echo "starting sshd (the backup file still exists)."
                    SSHD_SSH_OK=false
                fi
            else
                echo "No backup of /etc/ssh/sshd_config was taken during this run, so the"
                echo "modified configuration is left in place. Fix it by hand before"
                echo "starting sshd."
                SSHD_SSH_OK=false
            fi
        fi
    fi

    if [ "$SSHD_SSH_OK" = true ]; then
        echo
        echo "Testing sshd configuration (/opt/fil/sbin/sshd -t)..."
        echo
        if /opt/fil/sbin/sshd -t; then
            echo "sshd configuration confirmed!"
        else
            echo
            echo "Cannot run sshd! If you want to use sshd, fix the errors above and run"
            echo "./setup.sh --ssh-setup"
            SSHD_SSH_OK=false
        fi
    fi
fi

echo
echo "Checking systemd sshd service integration..."
echo

# Tracks the systemd setup outcome for the final summary.
#   na      = systemd is not running, or no action was applicable
#   ok      = either already configured, or we configured it successfully
#   skipped = configuration was needed and offered, but declined / not done
#   failed  = we attempted but something went wrong
SSHD_SYSTEMD_STATUS=na

set +e

# --- systemd helpers ---

# Is a unit's effective ExecStart already configured to run
# /opt/fil/sbin/sshd? systemctl show -p ExecStart prints the property as
# a structured value like 'ExecStart={ path=/usr/sbin/sshd ; argv[]=...';
# we match the specific path= and argv[]= fields rather than the whole
# line so that a unit which only *mentions* the path elsewhere does not
# false-positive.
systemd_unit_uses_fil_sshd() {
    show=$(systemctl show -p ExecStart "$1" 2>/dev/null)
    case "$show" in
        *"path=/opt/fil/sbin/sshd"*|*"argv[]=/opt/fil/sbin/sshd"*) return 0 ;;
    esac
    return 1
}

# Is a unit currently active? Avoid --quiet because that flag is newer
# than the systemd version on some long-lived enterprise distros; check
# the exit status with stdout redirected to /dev/null instead.
systemd_unit_active() {
    systemctl is-active "$1" >/dev/null 2>&1
}

# Extract the executable path that a unit's first ExecStart entry uses.
# 'systemctl show -p ExecStart' prints a structured value containing a
# 'path=...' field which is the source-of-truth path the unit will
# actually run; that may differ from any path we guessed by probing
# the filesystem (Arch/Omarchy puts sshd in /usr/bin/sshd even when
# /usr/sbin/sshd resolves to the same binary by symlink, and openSUSE
# uses /usr/lib/openssh/sshd, etc.). Prints the path on stdout, or
# nothing if the unit has no ExecStart with a 'path=' field.
systemd_unit_sshd_path() {
    systemctl show -p ExecStart "$1" 2>/dev/null \
        | sed -n 's/.*path=\([^ ;]*\).*/\1/p' \
        | head -1
}

# Join systemd unit-file line continuations. Lines that end with `\`
# (optionally followed by whitespace) are concatenated with the next
# line. The output stream has one logical directive per line, which is
# what the drop-in generator wants to scan.
systemd_join_continuations() {
    awk '
        /\\[[:space:]]*$/ {
            sub(/\\[[:space:]]*$/, "")
            accumulator = accumulator $0
            next
        }
        { print accumulator $0; accumulator = "" }
        END { if (accumulator != "") print accumulator }
    '
}

# Generate the drop-in body for one existing unit. Stdin is the
# systemctl-cat output (with continuations already joined); $1 is the
# sshd path to look for (read from systemd_unit_sshd_path - never
# guessed). For each Exec{Start,StartPre,StartPost,Reload,Stop,StopPost}
# line whose value mentions that path, emit a `Key=` clear followed by
# a `Key=...replaced` line. The sed substitution is anchored at
# start-of-line, '=', or whitespace and ended at whitespace or
# end-of-line so that a path embedded in a config argument (e.g.
# -f /tmp/usr/sbin/sshd.conf) is not corrupted.
systemd_emit_dropin_lines() {
    sshd_path=$1
    # Escape ERE metacharacters that could appear in unusual sshd paths
    # before splicing into the substitution pattern. We use sed -E (ERE)
    # below; the '|' delimiter conflicts with ERE alternation, so we use
    # '#' instead and escape any literal '#' in the path.
    sshd_path_for_sed=$(printf '%s\n' "$sshd_path" \
        | sed 's#[][\\/.&^$*?+(){}|#]#\\&#g')
    while IFS= read -r line; do
        trimmed=$(printf '%s' "$line" | sed 's/^[[:space:]]*//')
        case "$trimmed" in
            ExecStart=*|ExecStartPre=*|ExecStartPost=*|ExecReload=*|ExecStop=*|ExecStopPost=*)
                case "$trimmed" in
                    *"$sshd_path"*)
                        key="${trimmed%%=*}"
                        # Match the path only when preceded by start-of-line,
                        # '=', or whitespace, and followed by whitespace or
                        # end-of-line; this leaves paths embedded inside an
                        # argument (e.g. -f /tmp/usr/sbin/sshd.conf) alone.
                        replaced=$(printf '%s' "$trimmed" \
                            | sed -E "s#(^|[=[:space:]])${sshd_path_for_sed}([[:space:]]|\$)#\\1/opt/fil/sbin/sshd\\2#g")
                        printf '%s=\n%s\n' "$key" "$replaced"
                        ;;
                esac
                ;;
        esac
    done
}

# --- systemd main block ---

if [ ! -d /run/systemd/system ]; then
    echo "systemd is not running on this system - /opt/fil/sbin/sshd will not be"
    echo "wired into any init system. You can run it directly or set up your own"
    echo "service definition by hand."
else
    # Detect existing unit and socket.
    EXISTING_UNIT=""
    for unit in sshd.service ssh.service; do
        if systemctl cat "$unit" >/dev/null 2>&1; then
            EXISTING_UNIT="$unit"
            break
        fi
    done

    EXISTING_SOCKET=""
    for sock in sshd.socket ssh.socket; do
        if systemctl cat "$sock" >/dev/null 2>&1; then
            EXISTING_SOCKET="$sock"
            break
        fi
    done

    if [ "$SSHD_SELINUX_OK" != true ] || [ "$SSHD_SSH_OK" != true ]; then
        # If the SELinux or SSH config steps did not complete cleanly, the new sshd is
        # unlikely to start, so bail.
        echo "Skipping systemd sshd service integration because an earlier step did not"
        echo "complete cleanly:"
        if [ "$SSHD_SELINUX_OK" != true ]; then
            echo "  - SELinux labeling for /opt/fil"
        fi
        if [ "$SSHD_SSH_OK" != true ]; then
            echo "  - SSH configuration / key / privilege-separation setup"
        fi
        echo "(see the warnings above). Wiring sshd into systemd before these are sorted"
        echo "out could leave you with a broken sshd service. After fixing the underlying"
        echo "issue you can retry with: ./setup.sh --ssh-setup"
        SSHD_SYSTEMD_STATUS=skipped
    elif [ -n "$EXISTING_UNIT" ] && systemd_unit_uses_fil_sshd "$EXISTING_UNIT"; then
        # Idempotent fast-path: if an existing unit is already configured to
        # run /opt/fil/sbin/sshd, just report that and optionally restart.
        # This check runs *before* the SELinux/SSH gating so that a re-run of
        # --ssh-setup which had a transient SELinux failure still reports the
        # systemd state correctly instead of pretending it does not know.
        echo "$EXISTING_UNIT is already configured to use /opt/fil/sbin/sshd -"
        echo "no systemd override needed."
        SSHD_SYSTEMD_STATUS=ok
        if systemd_unit_active "$EXISTING_UNIT"; then
            echo "$EXISTING_UNIT is currently active - restarting to pick up any changes."
            restart_err=$(systemctl restart "$EXISTING_UNIT" 2>&1)
            restart_rc=$?
            if [ "$restart_rc" = 0 ] && systemd_unit_active "$EXISTING_UNIT"; then
                echo "Restarted $EXISTING_UNIT."
            else
                echo "WARNING: $EXISTING_UNIT did not come back up cleanly after restart."
                if [ -n "$restart_err" ]; then
                    echo "    $restart_err"
                fi
                echo "Check 'journalctl -u $EXISTING_UNIT' for details."
                SSHD_SYSTEMD_STATUS=failed
            fi
        fi
    elif [ -n "$EXISTING_UNIT" ]; then
        # Case E: existing service unit, points at distribution sshd.
        # Read the actual path the unit's ExecStart uses straight from
        # systemctl; this is the only path we can safely redirect from,
        # because it's exactly the literal string we need to find in
        # 'systemctl cat' output. Do NOT fall back to SYS_SSHD or any
        # hardcoded path - on systems where the two disagree (Arch /
        # Omarchy: unit uses /usr/bin/sshd, /usr/sbin/sshd is a
        # different symlink to the same binary; or openSUSE where the
        # unit uses /usr/lib/openssh/sshd) the wrong path produces a
        # silent no-op drop-in.
        EXISTING_UNIT_SSHD_PATH=$(systemd_unit_sshd_path "$EXISTING_UNIT")
        if [ -z "$EXISTING_UNIT_SSHD_PATH" ]; then
            echo "WARNING: Could not extract the sshd path from $EXISTING_UNIT"
            echo "(systemctl show -p ExecStart returned no path= field). Cannot"
            echo "generate a drop-in without knowing what string to replace."
            echo "Inspect with:"
            echo "    systemctl cat $EXISTING_UNIT"
            echo "    systemctl show -p ExecStart $EXISTING_UNIT"
            echo "and apply the redirect by hand following sshd_setup.md."
            SSHD_SYSTEMD_STATUS=failed
        else
            echo "Found existing $EXISTING_UNIT pointing at the distribution sshd"
            echo "($EXISTING_UNIT_SSHD_PATH). Will create a systemd drop-in at:"
            echo "    /etc/systemd/system/$EXISTING_UNIT.d/fil-c.conf"
            echo "that redirects ExecStart/ExecStartPre/ExecReload lines that mention"
            echo "$EXISTING_UNIT_SSHD_PATH to /opt/fil/sbin/sshd. Other directives in the"
            echo "distribution unit (EnvironmentFile, KillMode, hardening flags, etc.)"
            echo "are left unchanged."
            echo
            echo "WARNING: After writing the drop-in, this will run 'systemctl"
            echo "daemon-reload' and 'systemctl restart $EXISTING_UNIT', which will"
            echo "RESTART THE SSH SERVICE. Under normal conditions (the distribution"
            echo "unit uses KillMode=process) restarting sshd does not interrupt"
            echo "already-connected SSH sessions, only the main listener. Make sure"
            echo "you have a way back in if something goes wrong before proceeding."
            echo

            if [ "$UNATTENDED" = false ]; then
                echo "Type YES (in all caps) to proceed with systemd sshd service integration, or"
                echo "anything else to skip. (You can re-run this later with: ./setup.sh --ssh-setup)"
                read -r systemd_response
            elif [ "$FULL_SETUP" = true ]; then
                systemd_response=YES
            else
                systemd_response=NO
                echo "Skipping systemd setup (--unattended without --full-setup)."
                echo "You can run systemd setup later with: ./setup.sh --ssh-setup"
            fi

            if [ "$systemd_response" = "YES" ]; then
                echo
                DROP_IN_DIR="/etc/systemd/system/$EXISTING_UNIT.d"
                DROP_IN="$DROP_IN_DIR/fil-c.conf"

                # Generate the drop-in body in a variable first so we can
                # sanity-check that we actually emitted Exec* override lines.
                # If we didn't, writing an empty body and restarting would
                # silently leave the distro sshd in place (no redirect).
                DROP_IN_BODY=$(systemctl cat "$EXISTING_UNIT" 2>/dev/null \
                                   | systemd_join_continuations \
                                   | systemd_emit_dropin_lines "$EXISTING_UNIT_SSHD_PATH")

                case "$DROP_IN_BODY" in
                    *Exec*=*)
                        drop_in_ok=true
                        ;;
                    *)
                        drop_in_ok=false
                        ;;
                esac

                if [ "$drop_in_ok" = false ]; then
                    echo "WARNING: Scanned $EXISTING_UNIT for Exec* lines mentioning"
                    echo "'$EXISTING_UNIT_SSHD_PATH' but found none. The drop-in would"
                    echo "have no effect (the distribution sshd would keep running)."
                    echo
                    echo "This usually means the unit refers to sshd by a different path"
                    echo "than the installer expected. Inspect the unit with:"
                    echo "    systemctl cat $EXISTING_UNIT"
                    echo "and apply the redirect by hand following sshd_setup.md."
                    SSHD_SYSTEMD_STATUS=failed
                elif ! mkdir_err=$(mkdir -p "$DROP_IN_DIR" 2>&1); then
                    echo "WARNING: Failed to create $DROP_IN_DIR: $mkdir_err"
                    SSHD_SYSTEMD_STATUS=failed
                else
                    {
                        echo "# Generated by Fil-C setup.sh"
                        echo "# Remove with: systemctl revert $EXISTING_UNIT"
                        echo "[Service]"
                        printf '%s\n' "$DROP_IN_BODY"
                    } > "$DROP_IN"
                    echo "Wrote $DROP_IN with contents:"
                    sed 's/^/    /' "$DROP_IN"
                    echo

                    reload_err=$(systemctl daemon-reload 2>&1)
                    reload_rc=$?
                    if [ "$reload_rc" != 0 ]; then
                        echo "WARNING: 'systemctl daemon-reload' failed: $reload_err"
                        SSHD_SYSTEMD_STATUS=failed
                    else
                        echo "Reloaded systemd."
                        restart_err=$(systemctl restart "$EXISTING_UNIT" 2>&1)
                        restart_rc=$?
                        if [ "$restart_rc" != 0 ]; then
                            echo "WARNING: Failed to restart $EXISTING_UNIT: $restart_err"
                            echo "Check 'journalctl -u $EXISTING_UNIT' for details."
                            SSHD_SYSTEMD_STATUS=failed
                        elif ! systemd_unit_active "$EXISTING_UNIT"; then
                            echo "WARNING: After restart, $EXISTING_UNIT is not active."
                            echo "Check 'journalctl -u $EXISTING_UNIT' for details."
                            SSHD_SYSTEMD_STATUS=failed
                        elif ! systemd_unit_uses_fil_sshd "$EXISTING_UNIT"; then
                            echo "WARNING: After restart, $EXISTING_UNIT does not appear to be"
                            echo "running /opt/fil/sbin/sshd. Inspect:"
                            echo "    systemctl show -p ExecStart $EXISTING_UNIT"
                            echo "Check 'journalctl -u $EXISTING_UNIT' for details."
                            SSHD_SYSTEMD_STATUS=failed
                        else
                            echo "Verified: $EXISTING_UNIT is now active and running" \
                                 "/opt/fil/sbin/sshd."
                            SSHD_SYSTEMD_STATUS=ok
                        fi
                    fi
                fi
            else
                SSHD_SYSTEMD_STATUS=skipped
            fi
        fi
    elif [ -n "$EXISTING_SOCKET" ]; then
        # Case D: socket but no service. Weird, refuse to touch it.
        echo "WARNING: Found $EXISTING_SOCKET but no sshd.service or ssh.service."
        echo "This is an unusual configuration that the installer does not know how"
        echo "to handle automatically. /opt/fil/sbin/sshd was NOT set up to start"
        echo "automatically. You will need to wire it in by hand."
        SSHD_SYSTEMD_STATUS=skipped
    else
        # Case C: no service unit at all. Offer to create a minimal one.
        echo "No existing sshd.service or ssh.service found on this systemd."
        echo "Will create a minimal /etc/systemd/system/sshd.service that runs"
        echo "/opt/fil/sbin/sshd, enable it to start on boot, and start it now."
        echo
        echo "WARNING: This will create and START a new sshd. Make sure you have a"
        echo "way back in if something goes wrong."
        echo

        if [ "$UNATTENDED" = false ]; then
            echo "Type YES (in all caps) to proceed with systemd sshd service integration, or"
            echo "anything else to skip. (You can re-run this later with: ./setup.sh --ssh-setup)"
            read -r systemd_response
        elif [ "$FULL_SETUP" = true ]; then
            systemd_response=YES
        else
            systemd_response=NO
            echo "Skipping systemd sshd service integration (--unattended without --full-setup)."
            echo "You can run systemd setup later with: ./setup.sh --ssh-setup"
        fi

        if [ "$systemd_response" = "YES" ]; then
            echo
            # Type=notify is supported by the Fil-C OpenSSH build (it
            # includes the Debian systemd-notify patches), and means
            # systemctl start only returns once sshd has bound its
            # listening sockets, so a crash-on-bind is reported as a
            # start failure rather than silently succeeding.
            cat > /etc/systemd/system/sshd.service <<'EOF'
# Generated by Fil-C setup.sh
[Unit]
Description=Fil-C OpenSSH server daemon
Documentation=man:sshd(8) man:sshd_config(5)
After=network.target

[Service]
Type=notify
ExecStart=/opt/fil/sbin/sshd -D
KillMode=process
Restart=on-failure
RestartSec=10s

[Install]
WantedBy=multi-user.target
EOF
            echo "Wrote /etc/systemd/system/sshd.service"

            reload_err=$(systemctl daemon-reload 2>&1)
            reload_rc=$?
            if [ "$reload_rc" != 0 ]; then
                echo "WARNING: 'systemctl daemon-reload' failed: $reload_err"
                SSHD_SYSTEMD_STATUS=failed
            else
                enable_err=$(systemctl enable sshd.service 2>&1)
                enable_rc=$?
                start_err=$(systemctl start sshd.service 2>&1)
                start_rc=$?
                if [ "$start_rc" != 0 ] || ! systemd_unit_active sshd.service; then
                    echo "WARNING: sshd.service did not come up cleanly."
                    if [ -n "$start_err" ]; then
                        echo "    $start_err"
                    fi
                    echo "Check 'journalctl -u sshd.service' for details."
                    SSHD_SYSTEMD_STATUS=failed
                elif [ "$enable_rc" != 0 ]; then
                    echo "WARNING: sshd.service is running but enable failed:"
                    echo "    $enable_err"
                    echo "It will not start automatically on next boot. Resolve the"
                    echo "underlying problem and retry with: ./setup.sh --ssh-setup"
                    SSHD_SYSTEMD_STATUS=failed
                else
                    echo "Started and enabled sshd.service."
                    SSHD_SYSTEMD_STATUS=ok
                fi
            fi
        else
            SSHD_SYSTEMD_STATUS=skipped
        fi
    fi
fi

set -e

echo
echo "================================================================================"
if [ "$SSH_SETUP_ONLY" = true ]; then
    echo "                         SSH Setup Complete!"
else
    echo "                         Installation Complete!"
fi
echo "================================================================================"
echo
if [ "$SSH_SETUP_ONLY" = false ]; then
    echo "To use Fil-C, add /opt/fil/bin to your PATH:"
    echo "  export PATH=/opt/fil/bin:\$PATH"
    echo
fi

case "$SSHD_SYSTEMD_STATUS" in
    ok)
        echo "The Fil-C OpenSSH server (/opt/fil/sbin/sshd) is now wired into systemd."
        echo "See sshd_setup.md in this directory for what was configured and how to"
        echo "roll back."
        ;;
    skipped)
        if [ "$SSHD_SELINUX_OK" != true ] || [ "$SSHD_SSH_OK" != true ]; then
            echo "The Fil-C OpenSSH server (/opt/fil/sbin/sshd) was NOT wired into systemd"
            echo "because an earlier setup step did not complete cleanly (see above)."
            echo "After fixing the underlying issue you can retry with:"
            echo "    ./setup.sh --ssh-setup"
        else
            echo "The Fil-C OpenSSH server (/opt/fil/sbin/sshd) was NOT wired into systemd"
            echo "(setup was skipped). You can re-run it later with:"
            echo "    ./setup.sh --ssh-setup"
            echo "or set it up by hand following sshd_setup.md."
        fi
        ;;
    failed)
        echo "WARNING: systemd setup for /opt/fil/sbin/sshd did not complete cleanly"
        echo "(see messages above). After fixing the underlying issue you can retry with:"
        echo "    ./setup.sh --ssh-setup"
        echo "or set it up by hand following sshd_setup.md."
        ;;
    na|*)
        if [ "$SSHD_SELINUX_OK" = true ]; then
            echo "You can run the memory-safe OpenSSH server at /opt/fil/sbin/sshd."
            echo "See sshd_setup.md for guidance on running it under systemd."
        else
            echo "You can use the memory-safe OpenSSH server at:"
            echo "  /opt/fil/sbin/sshd"
            echo
            echo "WARNING: SELinux labeling for /opt/fil/sbin/sshd was not completed"
            echo "(see above). Running it under systemd is unlikely to work until you"
            echo "apply a SELinux label. After fixing this you can retry the SSH"
            echo "setup with:"
            echo "    ./setup.sh --ssh-setup"
        fi
        ;;
esac
echo

echo "Post-quantum (ML-DSA) host keys:"
if [ "$PQ_CFG_FOUND" = unknown ]; then
    echo "  Post-quantum host key status was not checked because the SSH"
    echo "  configuration phase did not run."
else
    if [ "$PQ44_PRESENT" = true ] && [ "$PQ87_PRESENT" = true ]; then
        echo "  - Post-quantum host keys are present in /etc/ssh:"
        echo "      $PQ_MLDSA44_KEY"
        echo "      $PQ_MLDSA87_KEY"
    elif [ "$PQ44_PRESENT" = true ]; then
        echo "  - ML-DSA-44 + Ed25519 host key present: $PQ_MLDSA44_KEY"
        echo "  - ML-DSA-87 + P-384 host key missing (generate with /opt/fil/bin/ssh-keygen -A)"
    elif [ "$PQ87_PRESENT" = true ]; then
        echo "  - ML-DSA-44 + Ed25519 host key missing (generate with /opt/fil/bin/ssh-keygen -A)"
        echo "  - ML-DSA-87 + P-384 host key present: $PQ_MLDSA87_KEY"
    else
        echo "  - No post-quantum host keys in /etc/ssh. Generate them with:"
        echo "      /opt/fil/bin/ssh-keygen -A"
    fi
    if [ "$PQ_CFG_FOUND" = true ]; then
        if [ "$PQ_MATCH_GLOBAL_KEYWORDS" = true ]; then
            echo "  - FATAL: sshd will refuse to load sshd_config at startup: a HostKey"
            echo "    or HostKeyAlgorithms directive inside a Match block is rejected"
            echo "    (\"Directive '$PQ_MGK_KEYWORD' is not allowed within a Match block\","
            echo "    first at $PQ_MGK_FILE line $PQ_MGK_LINE). sshd will not start until"
            echo "    that directive is removed or moved out of Match scope, so nothing"
            echo "    about post-quantum loading or offering can be claimed until then."
        else
            if [ "$PQ44_OFFERED" = yes ]; then
                echo "  - PQ-capable clients negotiate ssh-mldsa44-ed25519 by default, with no"
                echo "    sshd_config changes."
            else
                echo "  - PQ-capable clients will NOT negotiate a post-quantum host key by default"
                echo "    (see the post-quantum section of the setup output above for why)."
            fi
            if [ "$PQ87_OFFERED" = yes ]; then
                echo "  - ssh-mldsa87-p384 is offered by default; clients can negotiate it by"
                echo "    requesting it, e.g.: ssh -o HostKeyAlgorithms=ssh-mldsa87-p384"
            else
                echo "  - ssh-mldsa87-p384 is not offered server-side, so clients that explicitly"
                echo "    request it cannot negotiate it (see the output above)."
            fi
        fi
    else
        echo "  - /etc/ssh/sshd_config did not exist (or was unreadable) when the"
        echo "    post-quantum check ran, so whether sshd will load and offer the"
        echo "    post-quantum host keys could not be determined. Create or repair"
        echo "    the configuration and re-run ./setup.sh --ssh-setup."
    fi
    if [ "$PQ_REVERTED" = true ]; then
        echo "  - NOTE: the sshd_config changes made by this run were REVERTED because"
        echo "    'sshd -t' rejected them; see the messages above."
    fi
fi
echo "  After installation, verify the negotiated host key with:"
echo "    /opt/fil/bin/ssh -v localhost 2>&1 | grep 'Server host key'"
echo

if [ "$SSH_SETUP_ONLY" = false ]; then
    echo "To compile C programs with Fil-C:"
    echo "  filcc -o program program.c -g -O"
    echo
    echo "To compile C++ programs with Fil-C++:"
    echo "  fil++ -o program program.cpp -g -O -std=c++20"
    echo
    echo "For more information, see README.md in the distribution directory."
    echo
fi
