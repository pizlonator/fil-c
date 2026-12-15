# Running Fil-C OpenSSH as Your System sshd

Copyright (c) 2026 Filip Pizlo. All Rights Reserved.

This document explains how to run the Fil-C build of OpenSSH at
`/opt/fil/sbin/sshd` instead of what comes on your system. On most Linux
systems, simply running `./setup.sh` will give you the option of making the
Fil-C OpenSSH service run by default instead of the memory-unsafe one that
your distribution shipped with. This document explains what that script did
as well as how to replicate its steps manually.

Fil-C is open source software provided AS IS, without warranty of any kind.
Nothing in this document is a guarantee of security or fitness for any
purpose. You should test the Fil-C OpenSSH server in your own environment
before relying on it, especially before pointing systemd at it on a machine
you care about. The procedure described below for switching systemd over to
a different sshd binary can lock you out of a remote machine if something
goes wrong, so read the section on testing and rollback carefully before you
start, and do not attempt it without console access or a second working way
in.

## Why use the Fil-C OpenSSH server

The Fil-C build of OpenSSH eliminates a broad class of memory safety bugs,
including things like the regreSSHion vulnerability (CVE-2024-6387). All
C files in OpenSSH and its dependencies (including OpenSSL, zlib, glibc,
pam, and other libraries) have been compiled with Fil-C. Fil-C catches all
memory safety issues at [runtime as Fil-C panics](https://fil-c.org/how).
The Fil-C port retains all of [OpenSSH's seccomp based sandbox
logic](https://fil-c.org/seccomp) and all of [OpenSSL's constant time crypto
hardening](https://fil-c.org/constant_time_crypto). Fil-C's performance
and memory usage overhead doesn't seem to impact OpenSSH under normal use
(even when doing things like large file transfers or X11 forwarding). The
included OpenSSH build supports common Linux sshd features like:

- pam
- seccomp
- systemd socket activation (but without a dependency on systemd)
- gssapi for authentication and kex

`/opt/fil/sbin/sshd` is based on OpenSSH 10.6p2 with small changes for Fil-C
compatibility plus Debian patches to support things like gssapi and systemd.

Using `/opt/fil/sbin/sshd` as a replacement has been tested on Ubuntu,
Rocky, Fedora, Debian, and Omarchy.

## What `setup.sh` already did for you

When you ran `./setup.sh`, the installer did a fair amount of work to make
`/opt/fil/sbin/sshd` run as a system service. It is worth understanding what
was actually changed on your system. If the setup script reported errors,
this document will try to help you fix those errors yourself.

If `/etc/ssh` did not exist, the installer created it. If the standard
configuration files (`ssh_config`, `sshd_config`, and `moduli`) were
missing, the installer copied them from
`/opt/fil/share/examples/ssh/`. Existing config files were left alone, so
if you already had a system OpenSSH installation the installer did not
touch your local customizations.

If any of the standard host keys (`ssh_host_rsa_key`,
`ssh_host_ecdsa_key`, `ssh_host_ed25519_key`, `ssh_host_mldsa44_ed25519_key`,
and `ssh_host_mldsa87_p384_key`, along with their `.pub` counterparts) were
missing, the installer ran `/opt/fil/bin/ssh-keygen -A` to generate them. Existing host keys were preserved. The installer also
checked the permissions on the host private keys. If any key was mode
`0640` and owned by the `ssh_keys` group, which is the old Red Hat
convention, the installer changed it to mode `0600`, which is the
convention that the Fil-C `/opt/fil/sbin/sshd` expects. Keys with
stranger permission patterns were left alone and reported as warnings,
since the installer cannot know whether those permissions are intentional.
Note that even on Red Hat systems that use `0640` permissions by default,
changing them to `0600` does not break the stock sshd.

The `sshd` privilege separation user and group were created if they were
missing. The user is created with `/opt/fil/var/lib/sshd` as its home
directory and `/bin/false` as its shell, which is the standard non-login
configuration. The installer also creates `/opt/fil/var/lib/sshd` itself
if it does not exist, since sshd's privilege separation can fail at
runtime if that directory is missing. If the user or group already
existed, the installer did not touch it.

Unless you used the `-u --full-setup` options, `./setup.sh` would have
prompted you before making any changes to your system's SSH configuration.
If you did not see any prompt, this means that the script determined that
your existing setup was already sufficient. If you used `-u` without
`--full-setup`, then the installer would not have done anything to your
SSH configuration.

The installer attempted to apply persistent SELinux labels for the
Fil-C binaries and runtime libraries under `/opt/fil`. The logic is
conservative. If SELinux is not active in the kernel, the installer
does nothing. If SELinux is active but the persistent labeling tools
(`semanage` and `restorecon`) are not installed, the installer warns
you and asks you to install the SELinux user-space tools and re-run
the SSH setup phase with `./setup.sh --ssh-setup` rather than trying
to limp along with `chcon` alone (which does not survive a future
`restorecon` or a full SELinux relabel).

When SELinux is active and the tools are present, the installer
registers persistent file context entries with `semanage fcontext -a`
and then applies them with `restorecon`. There are four label rules,
each one validated against a system reference path before the
installer commits to anything. The reference type must match what the
installer recognizes for that role; if it does not, the installer
refuses to label that target and prints what type it expected. The
four rules are: `/opt/fil/sbin/sshd` should match the type of
`/usr/sbin/sshd` (expected `sshd_exec_t`); `/opt/fil/sbin/unix_chkpwd`
should match `/usr/sbin/unix_chkpwd` (expected `chkpwd_exec_t`), which
is needed for PAM password checking from sshd's sandboxed domain;
`/opt/fil/lib/ld-fil1-x86_64.so` should match the system dynamic
loader (expected `ld_so_t`), with the installer probing the common
loader paths (`/lib64/ld-linux-x86-64.so.2`, the Debian/Ubuntu
multiarch path, and so on) to find one; and the shared libraries
under `/opt/fil/lib` should match the type that the system uses for
libc (expected `lib_t`), again with several candidate paths probed.

The shared-library rule is registered as a regex
(`/opt/fil/lib/.+\.so(\..+)?`), and the loader rule is registered as
a literal path, so SELinux's specificity matching picks the loader
rule for the loader and the library rule for everything else. If any
one rule fails (for example, because the system reference has an
unrecognized type), the installer skips that rule and continues with
the others, but it will not declare the SELinux setup successful
overall, and it will refuse to proceed with the systemd setup that
comes after, since starting sshd with partial labels can produce
hard-to-debug failures. After fixing the underlying problem you can
re-run the labeling step with `./setup.sh --ssh-setup`, which is
idempotent: it will report which labels are already in place and only
apply the ones that need changing.

Finally, if systemd is running on your machine and the earlier SELinux
and SSH configuration steps completed cleanly, the installer wired
`/opt/fil/sbin/sshd` into systemd as your system sshd. Unless you used
`-u --full-setup`, you should have received a prompt about systemd
configuration changes. If you used `-u` without `--full-setup`, then no
systemd changes were made.

The exact behavior depends on what was already on the machine. If there
was a stock `sshd.service` or `ssh.service` from your distribution, the
installer wrote a drop-in at `/etc/systemd/system/<unit>.d/fil-c.conf`
that redirects each `ExecStartPre`, `ExecStart`, and `ExecReload` line
mentioning `/usr/sbin/sshd` to `/opt/fil/sbin/sshd`, leaving every other
directive (`EnvironmentFile`, `KillMode`, hardening flags, sandboxing
directives, and so on) untouched. The installer then ran `systemctl
daemon-reload`, restarted the service, and verified that the running
unit was using `/opt/fil/sbin/sshd`. If neither `sshd.service` nor
`ssh.service` existed at all, the installer wrote a minimal
`/etc/systemd/system/sshd.service` that runs `/opt/fil/sbin/sshd -D`,
enabled it to start on boot, and started it. In both cases the installer
prompted you before doing any of this unless you used `--unattended
--full-setup`, and it skipped the step entirely if SELinux labeling or
SSH configuration had not completed cleanly. You can re-attempt the
systemd setup at any time by running `./setup.sh --ssh-setup`, which is
idempotent: it detects whether the systemd unit is already pointing at
`/opt/fil/sbin/sshd` and, if so, just restarts the service if it is
running rather than rewriting anything.

## Post-quantum host keys

The Fil-C OpenSSH build is based on OpenSSH 10.6p2, whose `ssh-keygen -A`
generates two post-quantum (ML-DSA) host key types in addition to the
classical ones:

- `ssh_host_mldsa44_ed25519_key` and `.pub` (ML-DSA-44 + Ed25519,
  algorithm name `ssh-mldsa44-ed25519`)
- `ssh_host_mldsa87_p384_key` and `.pub` (ML-DSA-87 + P-384, algorithm
  name `ssh-mldsa87-p384`)

The installer runs `ssh-keygen -A` if any of the standard host keys are
missing, so on a machine set up by `./setup.sh` all five key pairs
(RSA, ECDSA, Ed25519, and the two ML-DSA pairs) exist under `/etc/ssh`.

What sshd does with those keys depends on `sshd_config`, and by default
no configuration is needed. With no explicit `HostKey` directive, sshd
loads every standard key file, including both ML-DSA pairs; explicit
`HostKey` lines replace that default list, so the ML-DSA keys are then
only loaded when the directive names them. sshd only offers algorithms
for keys it actually loaded, filtered through the effective
`HostKeyAlgorithms` option, whose default mirrors the client's default
proposal. `ssh-mldsa44-ed25519` is the first entry in that default list,
so a post-quantum-capable client negotiates it automatically, with zero
`sshd_config` changes, as soon as the key exists. `ssh-mldsa87-p384` is
also in the default list (both the server's offer and the client's
proposal), right after the `ssh-mldsa44-ed25519` entries, so clients
that explicitly request it can negotiate it with no server-side opt-in;
default clients still negotiate `ssh-mldsa44-ed25519` because the client
proposal order decides. (For provenance: upstream OpenSSH first shipped
`ssh-mldsa87-p384` in master with it explicitly "Not yet enabled by
default" (commit fc6f2653, 2026-12-05) and enabled it in the default
proposal two days later (commit acb35033, 2026-12-07, "Thanks to RuSSH
and AsyncSSH for their interop success reports"); that enablement has
not shipped in a release yet - as of 10.6p2 the release notes only cover
the ML-DSA-44 algorithm (OpenSSH 10.6) - so this build, which folds the
post-10.6p2 master post-quantum work, matches upstream master here.)

Because the negotiation is governed by the configuration, `./setup.sh`
parses `sshd_config` (including the files pulled in by its `Include`
directives, one level deep, modeling how sshd reads them at its startup
parse - verified against the vendored OpenSSH sources and the Fil-C
binary's `sshd -t`/`sshd -T` behavior) and reports the
post-quantum state: which
ML-DSA host keys exist, whether sshd will load them, what a
post-quantum-capable client will negotiate by default, and whether
`ssh-mldsa87-p384` is offered server-side. This report is always printed,
even if you decline the rest of the SSH setup, and the same summary is
repeated at the end of the run. The Match/Include semantics it models:

- Criteria-`Match` blocks containing `HostKey` or `HostKeyAlgorithms`
  lines are a fatal configuration error, not conditional settings: both
  keywords are `SSHCFG_GLOBAL`, so sshd refuses to load the
  configuration at startup, exiting 255 with `Directive 'HostKey' is not
  allowed within a Match block` (attributed to the offending file's
  line, including when the line lives in an included file reached from
  Match scope). The installer flags such a configuration invalid,
  prints a prominent fatal warning, and suppresses all of its
  load/offer advice - nothing about post-quantum loading or offering is
  meaningful until the offending directive is removed or moved into the
  global (pre-`Match`) part of the file.
- `Match all` (the criterion `all`, case-insensitive, alone) closes
  conditional scope - it is the canonical idiom for ending a
  conditional section, so `HostKey` lines after it are global and the
  ML-DSA keys load. Any other criteria opens conditional scope.
- `Include`d files are parsed with their own `Match` state, following
  servconf.c's "Don't let included files clobber the containing file's
  Match state" (`oactive`) save/restore: the included contents inherit
  the enclosing scope at the `Include` point, `Match`-scope changes
  inside the include stay local to it, and after the include the outer
  file continues with exactly the scope it had before it - Match state
  never leaks into or out of an included file. A drop-in containing
  only `Match User bob` therefore leaves the rest of the main file
  global, so `HostKey` lines after the `Include` are global and the
  ML-DSA keys load. (An include reached from inside a `Match` block
  never leaves that scope: sshd parses it with `SSHCFG_NEVERMATCH`, so
  even `Match all` inside it cannot restore global scope.)

One situation causes the installer to
offer an edit to `sshd_config`; it is optional, written as a
clearly-marked block appended to the end of the file, and
skipped (with instructions for doing the edit by hand instead) when the
file contains a `Match` block, is not writable, or already has the
relevant setting:

- If your `sshd_config` sets explicit `HostKey` lines that do not name
  the ML-DSA key files, sshd will never load the unnamed post-quantum
  key(s) at all, even though they exist. The report says which of
  ML-DSA-44 + Ed25519 / ML-DSA-87 + P-384 is named and which is
  missing, and the installer offers to append a `HostKey` line for each
  missing key only (`/etc/ssh/ssh_host_mldsa44_ed25519_key` and/or
  `/etc/ssh/ssh_host_mldsa87_p384_key`). Like every other
  system-modifying prompt in the installer, this one conservatively
  requires typing `YES` (in all caps); anything else - including just
  pressing enter - skips the edit and prints the lines to add by hand
  instead. `-u --full-setup` accepts automatically and `-u` alone
  declines. sshd reads `sshd_config` only at startup: if you accept the
  edit while no `sshd`/`ssh` systemd unit is active, the installer says
  so and hints at restarting an already-running sshd (in the common
  path the installer restarts the unit later in the run).

Since `ssh-mldsa87-p384` is in the compiled-in default algorithm lists on
both ends, no `HostKeyAlgorithms` line is needed for it. When it is
unoffered anyway, the report distinguishes the causes in order:
the key file does not exist (`ssh-keygen -A` generates it); the key file
exists but sshd is not loading it, because the effective global
`HostKey` lines do not name it - there a `HostKeyAlgorithms` change
would be a no-op, since `HostKeyAlgorithms` cannot make sshd load a key
file, so the report points at the `HostKey` remedy instead (re-running
`./setup.sh --ssh-setup` and typing `YES` at the `HostKey`-append prompt
writes it safely in a managed block; a hand edit must also keep the
classical keys, because a global `HostKey` line replaces the default
host key list); the configuration is invalid outright (the fatal
`HostKey`/`HostKeyAlgorithms` inside a criteria-`Match` block above -
the report prints the fatal explanation instead of any "something is
excluding the algorithm" claim); a `Match` block with no explicit
`HostKeyAlgorithms` line (the installer refuses to append and points at
a hand edit placed before the first `Match` block); or an explicit
`HostKeyAlgorithms` line excludes it. For
the last case the installer does not touch the file (appending would be
dead text: the first `HostKeyAlgorithms` line wins) and instead prints
the file and line number it found, along with the exact edit to make -
the same guidance it prints when a line excludes `ssh-mldsa44-ed25519`,
which would drop the default post-quantum negotiation entirely. A
`HostKeyAlgorithms` value follows OpenSSH's real list grammar
(verified against the deployed sshd): only a leading `-` (remove the
listed algorithms from the default list), `+` (append them to the
default list), or `^` (place the listed patterns at the head of the
default list, default otherwise preserved) is special, and only as the
first character of the whole value. Any other value is a plain list
that sshd validates with `sshkey_names_valid2`, so its
comma-separated tokens must each be a key-type name (or a `*`/`?`
pattern that matches one): a `-` or `+` token in the middle of a plain
list is not a list form and makes the whole value invalid. In
particular, `HostKeyAlgorithms *,-ssh-mldsa87-p384` does NOT enable
everything - it makes sshd refuse to start entirely (fatal `Bad key
types '*,-ssh-mldsa87-p384'`, exit 255), and a hand-written value with
a stray `!` or mid-list `+`/`-` token does the same. A `!`-prefixed
token vetoes only inside a `-` removal list; anywhere else (plain,
`+`, or `^` values) sshd rejects the value too (fatal
`assemble_algorithms: hostkeyalgorithms: invalid argument`, exit
255). So `HostKeyAlgorithms -*,!ssh-mldsa87-p384` (a removal list)
keeps `ssh-mldsa87-p384` while removing the other default entries, and
`HostKeyAlgorithms ^ssh-mldsa87-p384` keeps both ML-DSA algorithms
offered. The installer's matcher is deliberately lenient with values
real sshd rejects (it still reports what the value would do if it
loaded) and always validates any configuration change with
`/opt/fil/sbin/sshd -t`, which reports the exact fatal error before
the change is kept - so a bad value can never silently break the
configuration, but do not hand-write one: sshd will not start while
the value stands. Note also that a `^` (or plain) list whose patterns
match no key type at all, e.g. `^ssh-foo`, is rejected outright by the
same parse-time validation (fatal `Bad key types '^ssh-foo'`, exit
255).

Every block the installer appends is wrapped in marker lines:

```
# BEGIN FIL-C OPTFIL MANAGED BLOCK - added by optfil setup.sh <timestamp>
HostKey /etc/ssh/ssh_host_mldsa44_ed25519_key
HostKey /etc/ssh/ssh_host_mldsa87_p384_key
# END FIL-C OPTFIL MANAGED BLOCK
```

Before the first write of a run, the installer saves a timestamped copy
of `sshd_config` as `/etc/ssh/sshd_config.fil-c-backup-<timestamp>`, and
after writing it immediately runs `/opt/fil/sbin/sshd -t`. If the
modified configuration is rejected, the backup is restored automatically
and the failure is reported, so a rejected edit never survives the run.
The installer will not create a second copy of a block it already wrote:
re-running `./setup.sh --ssh-setup` detects the managed block (or
equivalent lines) and reports that the setting is already in place. To
undo an accepted change by hand, delete the whole `BEGIN`/`END` block
from `sshd_config` (or restore the backup file) and validate with
`/opt/fil/sbin/sshd -t` before restarting sshd.

After installation you can verify what was actually negotiated by
connecting with the Fil-C client and looking at the server host key line:

```bash
/opt/fil/bin/ssh -v localhost 2>&1 | grep 'Server host key'
```

With the default configuration this reports
`ssh-mldsa44-ed25519`. To have a client request the larger parameter set
explicitly, either ask for it once:

```bash
/opt/fil/bin/ssh -o HostKeyAlgorithms=ssh-mldsa87-p384 localhost
```

or list it in `ssh_config`, for example
`HostKeyAlgorithms ssh-mldsa87-p384,ssh-mldsa44-ed25519` (the client's
order decides what gets negotiated; the server offers both by default).

The same holds for post-quantum *user* keys. A `mldsa44-ed25519` user
key in `authorized_keys` works out of the box on both ends, and so does
a `mldsa87-p384` user key: that algorithm is in the default
`PubkeyAcceptedAlgorithms` list on both the client and the server, so no
`PubkeyAcceptedAlgorithms` opt-in is needed for it.

## Switching systemd over to `/opt/fil/sbin/sshd` by hand

The rest of this section describes the systemd setup procedure manually,
for readers who want to understand what `./setup.sh` did, who want to do
the setup by hand instead of letting the installer do it, or who need to
recover from a situation where the installer's automatic attempt did not
work. If `./setup.sh` already wired sshd into systemd successfully and
you can log in through `/opt/fil/sbin/sshd`, you do not need to do any
of this.

Before you change anything, understand the lockout risk. If you point
systemd at a misconfigured sshd, the service may fail to start, or it
may start but refuse logins. On a remote machine without console or
out-of-band access, that situation can leave you unable to get back in.
Before starting this procedure, make sure you have a way to recover if
sshd stops accepting logins. That can be a serial or KVM console, a
hypervisor console, a separate management interface, physical access,
or at minimum a second already-authenticated SSH session that you keep
open throughout the switchover. If none of these is available, do not
do this on a production machine. Try it on a disposable VM first.

To run the Fil-C build as your actual system sshd, you need to point
your existing systemd unit at the new binary, restart the service, and
confirm that you can still log in before you log out. The procedure
varies slightly by distribution because their stock sshd unit files
differ, and that variation is exactly what makes a one-size-fits-all
override file dangerous. Do not paste a generic override from somewhere
on the internet. Read your own distribution's unit first and write the
override from that.

On most distributions the unit is called `sshd.service` (Red Hat, Rocky,
Fedora, and CentOS) or `ssh.service` (Debian and Ubuntu). Find out which
one your system uses by running `systemctl status ssh` or `systemctl
status sshd`. Then read the current unit with `systemctl cat`:

```bash
systemctl cat sshd.service   # or ssh.service
```

Look at the `[Service]` section. Some of its `ExecStartPre=`, `ExecStart=`,
and `ExecReload=` lines will mention `/usr/sbin/sshd`. The override needs
to redirect each of those lines at `/opt/fil/sbin/sshd`, and leave every
other directive (`EnvironmentFile=`, `Type=`, `KillMode=`, `Restart=`,
hardening flags, and so on) untouched so that the distribution's intent
is preserved. The way you redirect an `ExecStart`-family line in a
drop-in is to write the line twice: first the bare key with an empty
value to clear the inherited setting, and then the new value with
`/usr/sbin/sshd` replaced by `/opt/fil/sbin/sshd`. Lines whose value does
not mention `/usr/sbin/sshd` (such as
`ExecReload=/bin/kill -HUP $MAINPID`) are left alone.

A worked example for an Ubuntu `ssh.service` whose relevant lines look
like this:

```ini
ExecStartPre=/usr/sbin/sshd -t
ExecStart=/usr/sbin/sshd -D $SSHD_OPTS
ExecReload=/usr/sbin/sshd -t
ExecReload=/bin/kill -HUP $MAINPID
```

The override should look like this:

```ini
[Service]
ExecStartPre=
ExecStartPre=/opt/fil/sbin/sshd -t
ExecStart=
ExecStart=/opt/fil/sbin/sshd -D $SSHD_OPTS
ExecReload=
ExecReload=/opt/fil/sbin/sshd -t
```

The `ExecReload=/bin/kill ...` line is not in the override because the
original does not mention `/usr/sbin/sshd`. Both the original and any
hardening directives, environment files, and socket bindings stay in
effect through the layered distribution unit.

A worked example for a Rocky `sshd.service` whose relevant lines look
like this:

```ini
ExecStart=/usr/sbin/sshd -D $OPTIONS
ExecReload=/bin/kill -HUP $MAINPID
```

The override is correspondingly shorter:

```ini
[Service]
ExecStart=
ExecStart=/opt/fil/sbin/sshd -D $OPTIONS
```

Note that the Rocky example uses `$OPTIONS` rather than `$SSHD_OPTS`,
because that is what the Rocky unit's `EnvironmentFile=` populates. Do
not change the variable name in the override. The right value to use is
whatever the original unit used.

You can install an override either by running `systemctl edit
sshd.service` (or `ssh.service`) and editing the file the editor opens,
or by writing the drop-in directly to
`/etc/systemd/system/sshd.service.d/fil-c.conf` (substituting
`ssh.service.d` on Debian/Ubuntu). The `systemctl edit` approach is
slightly safer because it asks systemd to reload itself for you on exit.
Different versions of systemd populate the file differently. Some open
it empty, others open it with the current unit content as commented-out
lines for reference. Either way, the content above is what should end up
in it.

The empty `ExecStart=` line is important. It clears the value inherited
from the distribution unit before the new value is appended. Without it
you would end up with both binaries listed and systemd would refuse to
start the service.

Before restarting the service, validate the configuration with
`/opt/fil/sbin/sshd -t`. This catches typos in `sshd_config` and missing
host keys without taking the service down. It does not catch every
runtime failure. PAM stack mismatches, SELinux denials, AppArmor
profiles, systemd sandboxing directives inherited from the distribution
unit, seccomp restrictions, capability mismatches, and port conflicts
will only show up when sshd actually tries to start. A clean `-t` is a
necessary check, not a sufficient one.

Keep one root SSH session open while you do the switchover. Open a
second SSH session from somewhere else to confirm that logins still
work before you close the first session. Under normal conditions
restarting `sshd.service` does not interrupt existing SSH sessions,
because the distribution units use `KillMode=process` (or its
equivalent), which kills only the main listener and leaves
already-connected per-session children alone. That said, this is a
configuration choice in the unit, not a guarantee of the protocol, so
you should still keep a second session open during the switchover. If
something goes wrong, you can usually recover from the still-open
session by running `systemctl revert sshd.service` (or `ssh.service`)
and restarting the service. Note that revert only removes the override
you added. It does not undo the host keys, the SELinux labels, the
`sshd` user, or any other changes that `setup.sh` made earlier. If you
need to fully unwind those, you will have to do it manually.

Reload systemd and restart the service:

```bash
sudo systemctl daemon-reload
sudo systemctl restart sshd   # or 'ssh' on Debian/Ubuntu
sudo systemctl status sshd
```

If the status output shows `active (running)` and the `ExecStart=` line
points at `/opt/fil/sbin/sshd`, the systemd unit is now running the
Fil-C build of OpenSSH. Open a second terminal and test a login before
doing anything else.

If the service fails to start on a system that uses SELinux, the most
likely cause is that one or more of the Fil-C files under `/opt/fil` is
missing the SELinux label it needs. The installer tries to handle this
automatically by registering persistent file context entries for the
sshd binary, the `unix_chkpwd` PAM helper, the Fil-C dynamic loader,
and the Fil-C shared libraries, but if it printed warnings about
unrecognized reference types, or could not find `semanage` and
`restorecon`, you will need to apply the labels by hand. The four
rules the installer would have registered are listed below. Replace
the type names with whatever your distribution actually uses if they
differ from these defaults; you can read the system reference types
off the output of `ls -Z` on each reference path.

```bash
sudo semanage fcontext -a -t sshd_exec_t '/opt/fil/sbin/sshd'
sudo semanage fcontext -a -t chkpwd_exec_t '/opt/fil/sbin/unix_chkpwd'
sudo semanage fcontext -a -t ld_so_t '/opt/fil/lib/ld-fil1-x86_64\.so'
sudo semanage fcontext -a -t lib_t '/opt/fil/lib/.+\.so(\..+)?'
sudo restorecon -v /opt/fil/sbin/sshd /opt/fil/sbin/unix_chkpwd
sudo restorecon -R -v /opt/fil/lib
```

The order of the loader and library rules matters less than it looks,
because SELinux matches the most specific entry rather than the
first-registered one, but registering the loader rule (which uses a
literal path) before the library rule (which uses a regex) is a
defensive convention.

If `semanage` is not installed, you can install it with `dnf install
policycoreutils-python-utils` on Rocky and Fedora, or the equivalent
package on your distribution. Using `chcon` instead of `semanage` is
also possible but is not persistent: a future `restorecon` or full
SELinux relabel will revert the labels because the policy database
will not know about `/opt/fil`.

After the labeling change, restart the service again and check
`journalctl -u sshd` if it still misbehaves. The journal will usually
tell you which file or socket SELinux denied access to, which makes it
easier to track down any remaining policy mismatch. On distributions
that use AppArmor instead of SELinux (Debian and Ubuntu by default)
there is an analogous risk that the distribution's AppArmor profile for
sshd does not cover `/opt/fil/sbin/sshd`. If you see denials in
`dmesg` or the journal that mention `apparmor=`, you will need to
either disable the relevant profile or adjust it to cover the new path.

Finally, if you want to roll back at any point, `systemctl revert
sshd.service` deletes the override you added and returns the unit to
the distribution sshd, and a subsequent `systemctl restart sshd` brings
it back online. As noted above, revert only undoes the override itself.
The other changes that `setup.sh` made, including host keys, SELinux
labels, and the `sshd` user account, are not removed by revert and you
will need to clean those up by hand if you want a fully clean
uninstall.
