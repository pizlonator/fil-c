/*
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
// Internal git-compatible diff/patch/merge (no git binary invocation).
//
// diff output is unified with `diff --git a/<wid>/... b/<wid>/...` labels,
// `---`/`+++`, `@@` hunks, new/deleted file entries and rename entries, so
// `git apply` and `patch -p1` accept text hunks. Binary (NUL-bearing) files
// are carried as base64 `GIT binary patch` literal sections (projeny-internal
// encoding, documented in vcs.cc); the applier accepts them plus git-style
// diffs (a/b prefixes, /dev/null sides, new/deleted/old/new mode lines,
// rename from/to, `\ No newline at end of file`) with fuzz and -p1 semantics.
// Plain unified diffs (---/+++ blocks with no `diff --git` header, with or
// without a prose preamble before the first block) are accepted too; their
// labels strip like every other patch label, so they apply like `patch
// -p1` run inside the tree. Prefix-free plain labels (the `--- old/f
// +++ new/f` shape `diff -u` and recursive `diff -ruN` emit) resolve
// tree-guided with the same -p1 fallback: the whole label path when it
// exists in the target tree, else one component stripped. GNU diff -N
// also marks the nonexistent side of an add/delete block with an epoch
// timestamp (1970-01-01 00:00:00 +0000) instead of /dev/null; such a
// side reads as missing, so those blocks apply as creations/removals
// exactly like GNU patch applies them (a file emptied by an epoch-marked
// block is removed). GNU diff renders that stamp in the local zone, so
// west of UTC it carries the previous day's wall date (1969-12-31
// 16:00:00 -0800); projeny accepts any spelling naming the epoch
// instant. A plain block whose two sides name different paths
// applies to the old-side name, like GNU patch ("patching file <old
// name>"): plain diffs never rename — only explicit `rename from/to`
// headers do.
// A git `Binary files ... differ` stanza without a payload, or a foreign
// `GIT binary patch` section our base64 decoder rejects, parses as a binary
// block with no payload: it applies as a per-file failure (merge conflict),
// never as a hard error and never silently.
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <utility>
#include <vector>

// Compute the user diff between two on-disk trees. Labels are
// a/<wid>/... and b/<wid>/... where wid is the workdir basename.
// Includes rename detection. Binary files are emitted as base64 binary
// blocks (add/delete/modify/rename-with-content); pure renames and
// mode-only changes of binaries carry no payload.
std::string vcs_diff_trees(const std::string& base_tree, const std::string& workdir,
                           const std::string& wid);

// Options for the pending-aware diff below. A null pointer disables the
// corresponding behavior, so default-constructed options give exactly the
// plain tree diff of vcs_diff_trees.
struct VcsDiffOpts {
    // Pending `projeny mv` pairs (workdir-relative src -> dst). Each pair
    // is forced into a rename block even when content similarity would
    // never pair the sides, taking precedence over content-based pairing.
    // Sources that name no base-tree path (even after resolving through
    // `committed_patch`) are ignored: there is no delete side to pair.
    const std::vector<std::pair<std::string, std::string>>* forced_renames =
        nullptr;
    // The committed patch (wid-label form) to resolve pending rename
    // sources through when the base tree predates the committed renames
    // (commit diffs the raw archive). Null or empty: the base tree already
    // contains the committed renames (a fresh-setup expected tree).
    const std::string* committed_patch = nullptr;
    // Keep lists (workdir-relative; an entry also covers everything under
    // it, since add/rm/mv accept directories). When non-null, pure-add
    // blocks survive only when their new path is covered by `add_keep`
    // (untracked files — text, symlink, or binary — stay out), and rename
    // blocks survive only when a covered side justifies them: both sides
    // covered keeps the rename, one side degrades to that side's pure
    // delete/add, neither drops the block.
    const std::vector<std::string>* add_keep = nullptr;
    // When non-null, pure-delete blocks survive only when their old path
    // is covered by `delete_keep` (unregistered disappearances stay out;
    // the caller reports them via `disappeared`). Coverage through an
    // entry that is exactly a pending rename source (a moved directory)
    // additionally requires the file to have moved with the directory:
    // its counterpart under the rename destination must exist in the
    // workdir or be covered itself. A plain `rm` of a file inside a moved
    // directory is therefore unregistered — warned and left out — like a
    // plain rm anywhere else.
    const std::vector<std::string>* delete_keep = nullptr;
    // When true (the default), the keep filter degrades rename blocks the
    // way `add_keep`/`delete_keep` describe above: one covered side
    // renders as that side's pure delete/add, neither side drops the
    // block — what commit needs, since an untracked side must never enter
    // the stored patch, and a degraded block carries no trace of the
    // uncovered side. A caller that must see renames whole regardless of
    // keep coverage — setup, whose historical plain diff ran with null
    // keeps and never filtered — sets this false: every rename block then
    // stands as a rename (matching a null-keep diff for rename blocks),
    // while unpaired adds still obey `add_keep` and
    // `omit_untracked_add_blocks`. Only meaningful when a keep list is
    // non-null: with both null the filter does not run at all.
    bool degrade_partially_covered_renames = true;
    // Filled (sorted, uniqued) with the base-tree file paths missing from
    // the workdir and not covered by `delete_keep`: files that vanished
    // locally without `projeny rm`. Computed from the trees themselves, so
    // rename pairing can never hide one. Null: not collected.
    std::vector<std::string>* disappeared = nullptr;
    // Frozen-mtime attributes (workdir-relative path -> unix-epoch seconds).
    // When non-null, every emitted block for a path in the set carries the
    // extended header line `frozen-mtime <ts>` immediately after its
    // `diff --git` line (the same region as the old/new mode lines), so the
    // attribute survives a patch regenerated from scratch. Blocks for paths
    // absent from the set never carry the header, so a frozen entry whose
    // file was deleted (or renamed away) dies naturally. Header emission is
    // skipped for a path whose new side does not exist (a delete) and for
    // symlinks (freezing is a regular-file attribute); a frozen path that
    // is now a symlink warns, so its pin is dropped noisily, never
    // silently.
    const std::map<std::string, uint64_t>* frozen_mtimes = nullptr;
    // When true, a path in `frozen_mtimes` whose content and mode are
    // UNCHANGED between the two trees still gets a block: a bare
    // `diff --git a/X b/X` + `frozen-mtime <ts>` attribute-only block (no
    // ---/+++/hunks — the analogue of a mode-only block). Commit and rebase
    // set this so the frozen set survives a patch regenerated from scratch;
    // the uncommitted-diff command leaves it false, so a clean checkout of a
    // frozen project still diffs empty (a frozen mtime is not a local
    // change) and only modified frozen files carry the header there.
    bool frozen_attribute_blocks = false;
    // When true, pure-add blocks that the keep filtering would drop are
    // never emitted at all, and the omitted files' content is never read:
    // the engine diffs from stat data and loads content only for blocks it
    // actually emits (an omitted add costs one lstat plus one open probe,
    // never one read). Which
    // adds are omitted depends on `add_keep`: when it is non-null, exactly
    // the adds the keep filter would drop (the uncovered ones) are omitted,
    // so the returned patch is byte-identical to this flag being false —
    // the later filter's add-drop branch merely finds nothing left to drop;
    // when `add_keep` is null, EVERY pure-add block is omitted, and a caller
    // that only asks whether the diff holds anything (rebase's
    // uncommitted-work check) must then consult `untracked_adds`, because
    // the patch alone no longer answers that. Rename blocks that the keep
    // filter degrades to a pure add are NOT affected: they are not
    // pure-add blocks, so they are loaded and emitted as before, and the
    // flag cannot make the keep filter's own decision — the filter runs
    // exactly as it does without the flag. The escape-symlink refusal for
    // an unpaired add fires BEFORE the omit decision, exactly like the
    // unflagged diff (where emission — and its refusal — precede the keep
    // filter), so an untracked escape symlink dies at diff time either way.
    // The probe is the other thing the flag adds: before any add block is
    // emitted, every add the omit branch will skip gets one open() on its
    // file (no reads), so an unreadable REGULAR file still dies at diff
    // time with read_file_bytes' message instead of silently vanishing
    // from the diff — HEAD's plain diff read every file at collect time
    // and died loudly there regardless of caller, and omitting the block
    // must not turn that loud error into a silent pass. Symlinks and
    // directories are not probed (HEAD never opened those), and adds that
    // will be emitted — or that a rename consumed — need no probe either:
    // their own content loads die identically.
    bool omit_untracked_add_blocks = false;
    // Filled (sorted, uniqued before return, like `disappeared`) with the
    // workdir-relative new paths of the pure-add blocks omitted through
    // `omit_untracked_add_blocks`. Null: not collected. Only meaningful
    // together with that flag (nothing is omitted without it). Collected
    // from the pairing decision itself (the adds the engine chose not to
    // emit), so it answers for every untracked add regardless of how large
    // its content is — the content is never read for an omitted add.
    std::vector<std::string>* untracked_adds = nullptr;
};

// vcs_diff_trees with pending-op awareness (see VcsDiffOpts): forced
// rename pairing, keep-list filtering, and disappearance collection. All
// of it is off for default-constructed options.
std::string vcs_diff_trees_ex(const std::string& base_tree,
                              const std::string& workdir,
                              const std::string& wid, const VcsDiffOpts& opts);

// True when `rel` is exactly a `keep` entry or lives under a kept entry
// (add/rm/mv take directories, so keep entries may name directories and
// then cover everything under them). The shared keep-list predicate: the
// pending-aware diff and `commit`'s disappeared check both use it for
// their exact/under-a-directory coverage decisions.
bool vcs_covers_keep_path(const std::vector<std::string>& keep,
                          const std::string& rel);

// True for legacy scratch entries that must never be diffed or reported
// (left behind inside workdirs by older crashed runs; scratch now lives
// outside): ".projeny-tmp*" at the workdir root or under any directory.
// Exported so status/get-attributes/commit share the diff's filtering.
bool vcs_is_scratch_rel(const std::string& rel);

// Shared "delete-keep coverage with directory-move exception" rule, used by
// the pending-aware diff (vcs_diff_trees_ex) and commit's disappeared check:
// a deletion of `rel` is registered (covered) when `keep` names it exactly,
// or when it lives under a kept entry (add/rm take directories) — EXCEPT
// when that entry is exactly a pending rename source in `renames` (a
// directory move): there the file counts as covered only when it moved with
// the directory, i.e. `counterpart_exists` holds for the file's counterpart
// under the rename destination (the rename pairing handles content changes;
// the caller decides what "exists" means — see the two call sites, whose
// probes intentionally differ). Otherwise the deletion is unregistered: the
// diff drops the block / commit reports the path as disappeared. File
// rename sources cover exactly (rel == k), and their destinations are
// validated to exist before the caller runs.
bool vcs_delete_covered(
    const std::vector<std::string>& keep,
    const std::vector<std::pair<std::string, std::string>>* renames,
    const std::string& rel,
    const std::function<bool(const std::string&)>& counterpart_exists);

// Drop pure-deletion blocks whose deleted path is not in `keep` (workdir-
// relative). Used by setup to restore files that vanished without an
// explicit `projeny rm` (or rename source): only deletions listed in `keep`
// (pending removals plus pending rename sources) survive; every other
// deletion block (text or binary) is removed so a fresh setup restores the
// file. Rename, modify, add, and mode-only blocks are always kept.
std::string vcs_drop_deletes_not_in(const std::string& patch,
                                    const std::string& wid,
                                    const std::vector<std::string>& keep);

// Workdir-relative new paths of binary-add blocks in `patch` (binary blocks
// with a payload that create a file), plus the destinations of every binary
// rename block (payload-free pure renames included). Used by commit to tell
// previously committed binary adds and renames (tracked: keep them on every
// recommit) apart from truly untracked binaries (leave them out). The rename
// destinations belong here because commit re-derives its diff against the
// RAW archive, which predates every committed rename: when a committed
// rename's content diverged beyond rename detection (binaries never
// similarity-pair), the re-derived diff is a delete of the old path plus an
// add of the new one — and if that add were dropped as "untracked", the
// stored patch would lose the new file entirely and the next setup would
// resurrect the old path with the committed file silently gone.
std::vector<std::string> vcs_binary_add_paths(const std::string& patch,
                                              const std::string& wid);

// Workdir-relative new paths of pure-add blocks in `patch` (text, symlink
// and binary adds that create a file), plus the destinations of every rename
// block. Used by commit to tell previously committed adds and renames
// (tracked: keep them on every recommit) apart from truly untracked files
// (leave them out). The rename destinations belong here because commit
// re-derives its diff against the RAW archive, which predates every
// committed rename: when a committed rename's content has diverged beyond
// rename detection (below the 50% line-similarity threshold, or any binary
// whose bytes changed), the re-derived diff is a delete of the old path plus
// an add of the new one — and if that add were dropped as "untracked", the
// stored patch would lose the new file entirely and the next setup would
// resurrect the old path with the committed file silently gone. Where
// pairing re-finds the rename instead, the extra keep entry is harmless.
// treedir is the tree the patch targets (the workdir for apply): it lets
// prefix-free plain-diff labels resolve with the GNU patch -p1 fallback;
// pass "" when the target tree is unknown or the patch is
// projeny-generated.
std::vector<std::string> vcs_add_paths(const std::string& patch,
                                       const std::string& wid,
                                       const std::string& treedir);

// Workdir-relative deleted paths of pure-deletion blocks in `patch`
// (excluding renames). Used by commit to tell previously committed deletes
// (tracked: still deleted) apart from new disappearances. treedir is the
// tree the patch targets (the workdir for apply): it lets prefix-free
// plain-diff labels resolve with the GNU patch -p1 fallback; pass "" when
// the target tree is unknown or the patch is projeny-generated.
std::vector<std::string> vcs_deleted_paths(const std::string& patch,
                                           const std::string& wid,
                                           const std::string& treedir);

// (from, to) workdir-relative path pairs of every rename-shaped block in
// `patch`: blocks carrying `rename from`/`rename to` headers (projeny's own
// diff and `git diff -M` alike; already wid-stripped like every other
// patch path), plus git-style blocks whose ---/+++ sides name two
// different non-empty paths — exactly the shapes the applier moves. Plain
// unified blocks (no diff --git header) pair nothing: GNU diff has no
// rename syntax, so a differing-sides plain block applies to its old-side
// name instead of renaming. Used by `projeny apply` to record the patch's
// renames in the status file.
// Combined-diff blocks, empty sides, and identical sides pair nothing;
// pairs are deduplicated in patch order. treedir is the tree the patch
// targets (the workdir for apply): it lets prefix-free plain-diff labels
// resolve with the GNU patch -p1 fallback; pass "" when the target tree
// is unknown or the patch is projeny-generated.
std::vector<std::pair<std::string, std::string>> vcs_rename_pairs(
    const std::string& patch, const std::string& wid,
    const std::string& treedir);

// Drop pure-add blocks whose new path is not in `keep` (workdir-relative,
// exact or under-a-kept-dir). Used by commit so untracked files (never
// committed, never `add`ed) stay out of the patch like git leaves untracked
// files out, while explicitly `add`ed files and pending rename destinations
// (listed in `keep`) are carried. Rename, modify, delete and mode-only
// blocks are always kept.
std::string vcs_drop_adds_not_in(const std::string& patch,
                                 const std::string& wid,
                                 const std::vector<std::string>& keep);

// Drop binary-add blocks whose new path is not in `keep` (workdir-relative).
// Used by commit so untracked binaries (build junk, package tarballs written
// into the workdir) stay out of the patch like git leaves untracked files
// out, while explicitly `add`ed binaries and pending rename destinations
// (listed in `keep`) are carried. Text adds are never dropped.
std::string vcs_drop_binary_adds_not_in(const std::string& patch,
                                        const std::string& wid,
                                        const std::vector<std::string>& keep);

// How the applier may use already-applied detection (reverse matching).
//
// kAllowAlready: reverse-match "Already" decisions are live — a file holding
// the hunk's exact post-image (each deleted run anchored per
// hunk_matches_at, plus hunks_match_all's pre-image veto for slid matches)
// skips the block. This is the right mode whenever the target may genuinely
// already contain the patch: `projeny patch`, `projeny apply`, rebase's
// application onto the NEW upstream tarball (upstream may have incorporated
// the user's change — skipping is what recognizes that and keeps the drift
// repair), and the setup/rebase paths that merge a recorded user diff onto
// a freshly built tree.
//
// kFreshApply: the target tree was just extracted from the very tarball the
// patch was diffed against (setup's build_tree_from_patch, rebase's
// own-base check), so "already applied" is impossible by construction and
// reverse matching is pure bug surface (it is exactly how blank-line-only
// deletions used to be silently dropped in setup). Already decisions are
// skipped and every block is applied forward; a rename/missing-src block
// that cannot apply forward fails into the existing Failed handling, same
// as any other conflict.
enum class VcsApplyMode { kAllowAlready, kFreshApply };

// Apply `patch` (wid-label form, wid == `wid`) inside `treedir`.
// Returns true on full success; the tree may be partially patched on failure.
// In kAllowAlready mode, blocks already applied are skipped; in kFreshApply
// mode every block is applied forward (see the VcsApplyMode comment). Binary
// blocks compare and write raw bytes; unparseable binary blocks fail instead
// of dying.
bool vcs_apply_whole(const std::string& treedir, const std::string& patch,
                     const std::string& wid, VcsApplyMode mode);

// Apply each file block of `patch` individually. Returns per-block failures
// with workdir-relative paths (no indices into any other parser's output).
// In kAllowAlready mode, blocks already applied are skipped; in kFreshApply
// mode every block is applied forward (see the VcsApplyMode comment). Each
// entry carries a display name for
// error messages plus the list of workdir-relative files it touches for
// three-way merging (empty when the block has no parseable path, e.g. an
// unsupported combined-diff block).
struct VcsFailure {
    std::string display;
    std::vector<std::string> paths;
};

std::vector<VcsFailure> vcs_apply_per_file(const std::string& workdir,
                                            const std::string& patch,
                                            const std::string& wid,
                                            VcsApplyMode mode);

// Apply `patch` (wid-label form, wid == `wid`) inside `treedir`, writing
// git-style conflict markers inline for blocks that do not apply cleanly.
// Clean blocks (including already-applied ones in kAllowAlready mode) are
// applied as usual; in kFreshApply mode every block is applied forward
// (see the VcsApplyMode comment). Each
// failed block keeps the successfully applied hunks (modify blocks) or the
// current file (add/delete/rename blocks, including binary blocks, which
// never get inline markers) and records its workdir-relative
// path(s) in `conflicts` (callers sort/unique the list). Markers use
// "<<<<<<< current" / "=======" / ">>>>>>> patched" labels. Returns true
// when everything applied cleanly.
bool vcs_apply_with_conflicts(const std::string& treedir,
                              const std::string& patch, const std::string& wid,
                              std::vector<std::string>* conflicts,
                              VcsApplyMode mode);

// True when `patch` holds at least one recognizable diff block: a
// "diff --git"/"diff --cc"/"diff --combined" header, or a plain unified
// diff block ("--- label" followed by "+++ label" plus a "@@" hunk header,
// or a hunk-less /dev/null add or delete). Prose before or between blocks
// (a preamble, mail headers, a diffstat) never counts. Used by `projeny
// patch`/`apply` to refuse patches that hold no diffs at all.
bool vcs_patch_has_diff_blocks(const std::string& patch);

// All workdir-relative paths `patch` touches under `wid` (both sides of
// renames; display fallback when a block has no parseable path). Used to
// pick the right wid for `projeny patch` without trial application.
// treedir is the tree the patch targets (the workdir for apply): it lets
// prefix-free plain-diff labels resolve with the GNU patch -p1 fallback;
// pass "" when the target tree is unknown or the patch is
// projeny-generated.
std::vector<std::string> vcs_touched_paths(const std::string& patch,
                                           const std::string& wid,
                                           const std::string& treedir);

// Three-way merge one file: base (may be missing), ours (fresh setup file,
// may be missing), theirs (user file, may be missing) -> write merged result
// with conflict markers into dst_path. dst_root is the tree dst_path lives
// in (dst_path is join_path(dst_root, rel)); it names the member in
// diagnostics and bounds symlink targets the merge may create. Returns true
// if clean.
// Binary (NUL-bearing) sides merge byte-wise: agreement or a one-sided change
// wins cleanly, divergent binary changes keep the theirs bytes and report a
// conflict (markers would corrupt binary content).
bool vcs_merge_one_file(const std::string& base_file, const std::string& ours_file,
                        const std::string& theirs_file, const std::string& dst_path,
                        const std::string& dst_root);

// Displacement detection for the moved-chain rebase fallback (cmd_rebase).
// `base_bytes` is the reconstructed old side (a workdir copy with the patch
// reverse-applied): byte-exact base content INSIDE the patch's hunk
// pre-images, and the WORKDIR's own bytes outside them — uncommitted edits
// there are indistinguishable from stale committed content. `merged_bytes`
// is the tree file after the merge/application. `keep_ranges` are 0-based
// [start, end) line ranges in BASE coordinates (the hunk pre-images: the
// merge's resolutions and conflict markers live there).
//
// The function walks the same Myers script the three-way merge itself is
// built from, taken between the reconstructed old side and the merged
// result, and reports — writing and reverting NOTHING — whether any changed
// old-side range lies OUTSIDE those keep ranges. Such a range is a region
// where the merged content replaced the workdir's own bytes (the
// "displacement" the caller must surface): outside the pre-images the
// merge's base was really the workdir, the true old base is unreconstructable
// there, and the changed range is as likely the upstream move as uncommitted
// work — so the moved chain's content stands and the caller flags the file
// for the user to inspect instead of restoring anything. Returns true when a
// changed range outside the keep ranges exists.
bool vcs_detect_displaced_regions(
    const std::string& base_bytes, const std::string& merged_bytes,
    const std::vector<std::pair<size_t, size_t>>& keep_ranges);

// The frozen-mtime attributes recorded in `patch` (wid-label form):
// workdir-relative path -> unix-epoch seconds. Only blocks carrying a
// `frozen-mtime <ts>` extended header appear. Keys prefer the block's new
// path (a rename's destination over its source).
std::map<std::string, uint64_t> vcs_frozen_mtimes(const std::string& patch,
                                                  const std::string& wid);

// Rewrite `patch` (wid-label form) so its frozen-mtime headers exactly match
// `frozen`: each existing block for a frozen path gains (or has updated) its
// `frozen-mtime <ts>` header right after the `diff --git` line, blocks for
// paths absent from `frozen` lose the header (dropping the whole block when
// that leaves a bare `diff --git` husk), and frozen paths the patch does not
// mention yet gain a new attribute-only block. Frozen entries whose block is
// a deletion are left headerless (a frozen mtime needs a live file), and a
// rename records the header on its destination only. Returns the rewritten
// patch text (callers normalize it like any other generated patch).
std::string vcs_set_frozen_mtimes(const std::string& patch, const std::string& wid,
                                  const std::map<std::string, uint64_t>& frozen);

// Emit the single pure-add block for `rel` (a workdir-relative regular file
// or symlink under `tree_root`) exactly as vcs_diff_trees_ex emits an
// unpaired add: same labels, mode line, and content encoding. Used by setup
// to re-materialize an add block for an untracked file that collides with a
// file the new setup provides — a collision must reach the applier so it
// still skips (identical bytes), repairs the mode, or conflicts (divergent
// bytes) exactly as it did when the block rode inside the user diff. Dies
// on the same conditions the diff's add emission dies (escaping symlink
// target, unsupported file type).
std::string vcs_emit_add_block(const std::string& wid, const std::string& tree_root,
                               const std::string& rel);

// Emit just the HEADER of the pure-add block for `rel` (a workdir-relative
// regular file or symlink under `tree_root`) — exactly the two lines
// vcs_emit_add_block begins one with, the `diff --git` line (both labels
// name the live path, like git) plus the `new file mode` line — WITHOUT
// ever building the block's content region. Collection is stat-only: no
// byte of any regular file is read (not even a binary probe, since
// binary-ness only decides the payload region, which is never built), and
// a symlink reads only its link target. The same escape-symlink refusal
// vcs_emit_add_block dies with fires here too — belt and braces, since the
// diff that omitted the add already refused escape links before omitting.
// This is the report-sufficient prefix for every add shape: the harder
// setup report's consumer reads a block's paths and its header region only
// (block_is_pure_add scans header lines for "new file mode " and
// parse_diff_git_line needs only the "diff --git" line), while the payload
// region (---/+++/hunks for text, "GIT binary patch" plus the base64
// literal for binary) is what costs the read. For binary adds the report's
// old truncation already stopped AT the "GIT binary patch" line, and for
// empty files the full emitter itself stops after the mode line, so these
// two lines carry everything the report needs for text, binary, empty, and
// symlink adds. HEADER-ONLY by contract: consumers that apply blocks (the
// carry loop's collision/blocked re-materialization, which feeds the
// applier) must keep using vcs_emit_add_block, whose full block reaches
// the applier. Dies on the same conditions vcs_emit_add_block dies
// (escaping symlink target, unsupported file type).
std::string vcs_emit_add_block_header(const std::string& wid,
                                      const std::string& tree_root,
                                      const std::string& rel);
