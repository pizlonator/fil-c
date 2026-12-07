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
// Internal git-compatible unified diff, patch application (with fuzz), and
// three-way merge. No git binary is invoked anywhere.
//
// Line model: files are split on '\n' only (a trailing '\n' does not produce
// a final empty element; interior '\r' bytes from CRLF files are preserved
// as content). `ends_nl` records whether the file ends with '\n' (empty
// files report true; it is irrelevant for them).
#include "vcs.h"

#include "util.h"

#include "blake3/blake3.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <map>
#include <set>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// The frozen-mtime extended header prefix (`frozen-mtime <ts>`, emitted
// right after the `diff --git` line) and its length. File-scope static: the
// parse, emit, and edit paths all share it (a magic 13 invites typos).
static const char kFrozenMtimeHeader[] = "frozen-mtime ";
static const size_t kFrozenMtimeHeaderLen = sizeof(kFrozenMtimeHeader) - 1;

namespace {

// Split on '\n' without touching '\r'. A trailing '\n' does not produce a
// final empty element.
std::vector<std::string> split_raw(const std::string& s)
{
    std::vector<std::string> out;
    size_t i = 0;
    while (i < s.size()) {
        size_t j = s.find('\n', i);
        if (j == std::string::npos) {
            out.push_back(s.substr(i));
            break;
        }
        out.push_back(s.substr(i, j - i));
        i = j + 1;
    }
    return out;
}

struct FileLines {
    std::vector<std::string> lines;
    bool ends_nl = true;
};

FileLines split_content(const std::string& data)
{
    FileLines fl;
    if (data.empty())
        return fl; // empty file: no lines, ends_nl irrelevant (true)
    fl.ends_nl = data.back() == '\n';
    fl.lines = split_raw(data);
    // NOTE: no pop_back here. split_raw already drops the artifact of the
    // final terminator (a trailing '\n' yields no extra element), so a
    // trailing "" element is a real blank line and must be kept: dropping
    // it loses blank lines at end of file on every commit roundtrip.
    return fl;
}

std::string join_content(const std::vector<std::string>& lines, bool ends_nl)
{
    std::string out;
    for (const auto& l : lines) {
        out += l;
        out += '\n';
    }
    if (!ends_nl && !lines.empty())
        out.pop_back(); // drop the final terminator
    return out;
}

// One collected tree entry. LOUD WARNING about `content`: it holds bytes
// ONLY for symlinks (the link target — tiny, and needed verbatim by the
// unchanged test, rename pairing, and the escape refusal). Regular-file
// content is NOT stored here. The maps hold EVERY entry of BOTH trees in
// memory at once, so storing every file's bytes retained gigabytes for a
// tree holding untracked build output — the retention that made setup blow
// up RAM on in-place-built checkouts. Regular files therefore carry only
// stat data: their content is loaded on demand (the hash pass hashes it
// once for pairing; emission loads it transiently and frees it at scope
// end), so a tree of any size costs one lstat per file to collect.
struct Collected {
    bool is_symlink = false;
    bool is_exec = false; // regular files only
    bool is_binary = false; // regular files only: content holds NUL bytes.
                            // Filled by the diff's hash pass (hash_pending),
                            // not at collect time — collection is stat-only.
    std::string content;  // symlink: link target; regular: EMPTY (loaded on
                          // demand, never retained)
    // Symlinks only: the target does not stay inside the tree (absolute, or
    // resolving above the root). Recorded instead of refused so trees that
    // legitimately hold such links — upstream tarball fixtures like
    // gnome-autoar's tests/files/.../reference/arextract -> /tmp, which the
    // tar-unpack audit admits as leaf symlinks (tree.cc) — diff, status,
    // and commit like any other content: an unchanged escape link produces
    // no patch block. Blocks that would create or retarget an escape link
    // are refused at emit time (emit_block), which keeps commit from
    // storing a patch that setup would later have to refuse.
    bool link_escapes = false;
    std::string link_escape_resolved;
    // Size in bytes: regular files get st_size at collect time (re-filled
    // by the hash pass with the byte count actually read); symlinks get
    // the target's length there. Pairing's first cheap rejection test.
    uint64_t size = 0;
    // blake3 of the content (regular: file bytes; symlink: link target),
    // filled by the diff's hash pass and used to prefilter rename pairing's
    // content-equality test. has_hash guards the prefilter against an
    // unhashed entry's all-zero bytes (which would look like a real hash).
    unsigned char hash[32] = {0};
    bool has_hash = false;
};

void collect_into(const std::string& root, const std::string& rel,
                  std::map<std::string, Collected>& out, const std::string& what)
{
    std::string full = rel.empty() ? root : join_path(root, rel);
    struct stat st;
    if (lstat(full.c_str(), &st) != 0)
        die("cannot stat '" + full + "': " + strerror(errno));
    if (S_ISDIR(st.st_mode)) {
        for (const std::string& name : list_dir_names(full)) {
            std::string child = rel.empty() ? name : rel + "/" + name;
            collect_into(root, child, out, what);
        }
        return;
    }
    if (S_ISLNK(st.st_mode)) {
        Collected c;
        c.is_symlink = true;
        c.content = read_link_target(full);
        if (c.content.find('\0') != std::string::npos)
            die(what + ": '" + rel + "' is a binary file; binary files are not supported");
        // Targets that do not stay inside the tree (absolute, or resolving
        // above the root) are recorded, not refused: the link may have come
        // straight from the archive (see the Collected::link_escapes
        // comment). Only when a patch block would create or retarget such
        // a link is it a hard error, and that is enforced by emit_block.
        {
            std::string resolved;
            LinkResolve lr =
                resolve_link_target(dirname_of(rel), c.content, &resolved);
            if (lr == LinkResolve::Absolute) {
                c.link_escapes = true;
                c.link_escape_resolved = c.content;
            } else if (lr == LinkResolve::Escapes) {
                c.link_escapes = true;
                c.link_escape_resolved = resolved;
            }
        }
        out[rel] = c;
        return;
    }
    if (S_ISREG(st.st_mode)) {
        // STAT-ONLY collection: the bytes are deliberately not read here.
        // Content is loaded on demand — the hash pass reads each pending
        // deletion/addition exactly once to hash it for rename pairing, and
        // each emitted block loads only the sides it renders — so a tree
        // holding gigabytes of untracked build output costs exactly one
        // lstat per file here instead of one full read. (Symlinks are the
        // exception: their target is tiny and read eagerly below.)
        Collected c;
        c.is_symlink = false;
        c.is_exec = (st.st_mode & 0111) != 0;
        // is_binary starts false and is filled by the hash pass (a NUL
        // scan over the streamed bytes); content stays empty and the hash
        // stays unfilled until something actually needs the bytes.
        c.is_binary = false;
        c.size = (uint64_t)st.st_size;
        c.has_hash = false;
        out[rel] = c;
        return;
    }
    die(what + ": '" + rel + "' has unsupported file type; only regular files, "
        "symlinks and directories are supported");
}

std::string mode_of(const Collected& c)
{
    if (c.is_symlink)
        return "120000";
    return c.is_exec ? "100755" : "100644";
}

// ---- Myers line diff ----

struct Op {
    char kind; // ' ', '-', '+'
    std::string line;
};

// Myers O(ND) greedy diff with prefix/suffix trim and fallbacks for highly
// dissimilar inputs or edit distances beyond the adaptive D limit (emits a
// wholesale replacement then — see the D-limit computation below).
std::vector<Op> myers_lines(const std::vector<std::string>& a,
                            const std::vector<std::string>& b)
{
    size_t pre = 0;
    while (pre < a.size() && pre < b.size() && a[pre] == b[pre])
        ++pre;
    size_t suf = 0;
    while (suf < a.size() - pre && suf < b.size() - pre &&
           a[a.size() - 1 - suf] == b[b.size() - 1 - suf])
        ++suf;
    std::vector<std::string> am(a.begin() + pre, a.end() - suf);
    std::vector<std::string> bm(b.begin() + pre, b.end() - suf);

    std::vector<Op> out;
    for (size_t i = 0; i < pre; ++i)
        out.push_back({' ', a[i]});

    bool done_middle = false;
    // Fast paths.
    if (am.empty() && bm.empty()) {
        done_middle = true;
    } else if (am.empty() || bm.empty()) {
        // Pure insertion/deletion: no need for Myers.
        for (auto& l : am)
            out.push_back({'-', l});
        for (auto& l : bm)
            out.push_back({'+', l});
        done_middle = true;
    } else {
        size_t n = am.size(), m = bm.size();
        bool wholesale = false;
        if (n + m > 2000) {
            // Cheap similarity probe: fraction of am lines found in bm.
            std::unordered_multiset<std::string> bset(bm.begin(), bm.end());
            size_t common = 0;
            for (auto& l : am) {
                auto it = bset.find(l);
                if (it != bset.end()) {
                    ++common;
                    bset.erase(it);
                }
            }
            double ratio = (double)common / (double)(n > m ? n : m);
            if (ratio < 0.3)
                wholesale = true;
        }
        if (wholesale) {
            for (auto& l : am)
                out.push_back({'-', l});
            for (auto& l : bm)
                out.push_back({'+', l});
            done_middle = true;
        }
    }
    if (!done_middle) {
        size_t n = am.size(), m = bm.size();
        size_t maxd = n + m;
        // Myers is O((n+m)*D) time, and the backtrack needs one trace
        // snapshot (a copy of v, (2*maxd+1) ints) per D step — so both costs
        // scale with the edit distance D, not with the file size. Bound D
        // adaptively instead of giving up on big inputs: near-identical huge
        // files (one stray line in a 30k-line configure) stay exact, and the
        // wholesale fallback triggers only when the limit itself is exceeded
        // (mem_cap arithmetic alone targets ~512MB, but the worst-case trace
        // is (dlimit+1) row snapshots PLUS the live v row ≈ 640MB when the
        // 8-step floor binds; time is bounded by ~2e8 compared lines, and
        // 5000 D-steps outright). am and bm are both non-empty here, so
        // n + m >= 2 and neither division can divide by zero.
        const size_t kDLimit = 5000;
        size_t mem_cap =
            (size_t)((512ULL << 20) / ((2 * maxd + 1) * sizeof(int)));
        size_t time_cap = (size_t)(200000000ULL / (n + m));
        size_t dlimit = std::min({kDLimit, mem_cap, time_cap});
        if (dlimit < 8) {
            // Too big to bound exactly: emit the wholesale replacement.
            for (auto& l : am)
                out.push_back({'-', l});
            for (auto& l : bm)
                out.push_back({'+', l});
        } else {
            int off = (int)maxd;
            std::vector<int> v(2 * maxd + 1, -1);
            v[off + 1] = 0;
            std::vector<std::vector<int>> trace;
            trace.reserve((size_t)std::min(dlimit + 1, (size_t)8192));
            int found_d = -1;
            for (size_t d = 0; d <= maxd; ++d) {
                if (d > dlimit) {
                    found_d = -2; // give up
                    break;
                }
                for (int k = -(int)d; k <= (int)d; k += 2) {
                    int idx = off + k;
                    int x;
                    if (k == -(int)d || (k != (int)d && v[idx - 1] < v[idx + 1]))
                        x = v[idx + 1]; // down (insertion)
                    else
                        x = v[idx - 1] + 1; // right (deletion)
                    int y = x - k;
                    while ((size_t)x < n && (size_t)y < m && am[(size_t)x] == bm[(size_t)y]) {
                        ++x;
                        ++y;
                    }
                    v[idx] = x;
                    if ((size_t)x >= n && (size_t)y >= m) {
                        found_d = (int)d;
                        break;
                    }
                }
                trace.push_back(v);
                if (found_d >= 0)
                    break;
            }
            if (found_d == -2) {
                for (auto& l : am)
                    out.push_back({'-', l});
                for (auto& l : bm)
                    out.push_back({'+', l});
            } else {
                // Backtrack.
                std::vector<Op> rev;
                int x = (int)n, y = (int)m;
                for (int d = found_d; d > 0; --d) {
                    const std::vector<int>& vprev = trace[(size_t)d - 1];
                    int k = x - y;
                    int idx = off + k;
                    bool down = (k == -(int)d ||
                                 (k != (int)d && vprev[idx - 1] < vprev[idx + 1]));
                    int kprev = down ? k + 1 : k - 1;
                    int xprev = vprev[off + kprev];
                    int yprev = xprev - kprev;
                    while (x > xprev && y > yprev) {
                        --x;
                        --y;
                        rev.push_back({' ', am[(size_t)x]});
                    }
                    if (down) {
                        --y;
                        rev.push_back({'+', bm[(size_t)y]});
                    } else {
                        --x;
                        rev.push_back({'-', am[(size_t)x]});
                    }
                    x = xprev;
                    y = yprev;
                }
                while (x > 0 && y > 0) {
                    --x;
                    --y;
                    rev.push_back({' ', am[(size_t)x]});
                }
                while (x > 0) {
                    --x;
                    rev.push_back({'-', am[(size_t)x]});
                }
                while (y > 0) {
                    --y;
                    rev.push_back({'+', bm[(size_t)y]});
                }
                std::reverse(rev.begin(), rev.end());
                for (auto& o : rev)
                    out.push_back(o);
            }
        }
    }
    for (size_t i = 0; i < suf; ++i)
        out.push_back({' ', a[a.size() - suf + i]});
    return out;
}

struct Hunk {
    long old_start = 1;
    long old_count = 0;
    long new_start = 1;
    long new_count = 0;
    std::vector<Op> lines;
};

std::vector<Hunk> build_hunks(const std::vector<Op>& script, int context = 3)
{
    std::vector<Hunk> hunks;
    size_t n = script.size();
    // Change blocks: maximal runs containing '-' or '+'.
    struct Block {
        size_t s, e; // [s,e) in script
    };
    std::vector<Block> blocks;
    size_t i = 0;
    while (i < n) {
        if (script[i].kind == ' ') {
            ++i;
            continue;
        }
        size_t s = i;
        while (i < n && script[i].kind != ' ')
            ++i;
        blocks.push_back({s, i});
    }
    if (blocks.empty())
        return hunks;
    // Expand with context and merge overlaps (gap <= 2*context).
    struct Range {
        size_t s, e;
    };
    std::vector<Range> ranges;
    for (auto& b : blocks) {
        size_t s = b.s > (size_t)context ? b.s - (size_t)context : 0;
        size_t e = b.e + (size_t)context < n ? b.e + (size_t)context : n;
        if (!ranges.empty() && s <= ranges.back().e)
            ranges.back().e = e > ranges.back().e ? e : ranges.back().e;
        else
            ranges.push_back({s, e});
    }
    // Line numbers.
    for (auto& r : ranges) {
        long oc = 0, nc = 0;
        long ob = 0, nb = 0;
        for (size_t k = 0; k < r.s; ++k) {
            if (script[k].kind == ' ' || script[k].kind == '-')
                ++ob;
            if (script[k].kind == ' ' || script[k].kind == '+')
                ++nb;
        }
        for (size_t k = r.s; k < r.e; ++k) {
            if (script[k].kind == ' ' || script[k].kind == '-')
                ++oc;
            if (script[k].kind == ' ' || script[k].kind == '+')
                ++nc;
        }
        Hunk h;
        h.old_count = oc;
        h.new_count = nc;
        h.old_start = (oc == 0) ? ob : ob + 1;
        h.new_start = (nc == 0) ? nb : nb + 1;
        for (size_t k = r.s; k < r.e; ++k)
            h.lines.push_back(script[k]);
        hunks.push_back(h);
    }
    return hunks;
}

} // namespace

namespace {

// Lines of a collected entry for diffing. `content` is the side's content:
// for a symlink it is the link target (callers pass the Collected's own
// content string — symlinks keep their target there), for a regular file
// the transiently loaded bytes. Regular files split content; symlinks are
// a single line (the target) without trailing newline.
FileLines entry_lines(const Collected& c, const std::string& content)
{
    if (c.is_symlink) {
        FileLines fl;
        fl.lines.push_back(content);
        fl.ends_nl = false;
        return fl;
    }
    return split_content(content);
}

// The escape refusal of emit_block's new side, factored out so the omit-
// untracked-adds path can run the SAME refusal for add blocks it never
// emits. Today the refusal runs inside emit_block, and emission happens
// before the keep filter drops a block — so an untracked escape symlink has
// always died at diff time even when its add block was about to be filtered
// away. The omit path skips emission entirely, so it must call this first
// to preserve exactly that: an omitted add is still refused when it would
// create or retarget a link whose target leaves the tree. `new_c` may be
// null (no new side, nothing to refuse), and the messages are emit_block's
// verbatim (they read new_c->content, which stays legal here — symlinks
// keep their target in Collected).
void refuse_escaping_symlink_new_side(const std::string& old_rel,
                                      const std::string& new_rel,
                                      const Collected* new_c)
{
    if (new_c && new_c->is_symlink && new_c->link_escapes) {
        std::string live = new_rel.empty() ? old_rel : new_rel;
        if (new_c->content.empty() || new_c->content[0] == '/')
            die("patch block sets symlink '" + live + "' to absolute target '" +
                new_c->content + "'; refusing (symlink escape)");
        die("patch block sets symlink '" + live + "' to '" + new_c->content +
            "' (resolves to '" + new_c->link_escape_resolved +
            "'); refusing (link target escapes the tree)");
    }
}

std::string diff_label(const std::string& side, const std::string& wid,
                       const std::string& rel)
{
    return quote_git_path(side + "/" + wid + "/" + rel);
}

// Emit one file block. `old_rel`/`new_rel` are workdir-relative paths (one
// may be empty for add/delete but not both). `old_c`/`new_c` are null when
// the side is absent, and `old_content`/`new_content` carry that side's
// bytes: each is non-null exactly when its Collected is, and for a symlink
// side it points at the Collected's own target string (regular-file sides
// point at bytes the caller loaded transiently). The engine no longer keeps
// any file's content in memory, so emission receives just the bytes it
// renders. `rename` marks a rename pair (old_rel != new_rel with shared
// content lineage). `frozen` (usually the diff options'
// frozen_mtimes map) adds the `frozen-mtime <ts>` extended header for a
// frozen path, immediately after the `diff --git` line and before any
// old/new mode lines — the same header region the parser scans for modes.
// Returns block text ending with '\n'. Callers never invoke this for a pair
// with identical content, mode, and path: those are skipped before dispatch.
std::string emit_block(const std::string& wid, const std::string& old_rel,
                       const std::string& new_rel, const Collected* old_c,
                       const Collected* new_c, const std::string* old_content,
                       const std::string* new_content, bool rename,
                       int similarity,
                       const std::map<std::string, uint64_t>* frozen)
{
    // A block whose new side is a symlink creates or retargets that link
    // when the patch applies, so its target must stay inside the tree —
    // the same rule patch application enforces (write_target/
    // write_raw_target -> check_patch_link_target). Refusing here rather
    // than at apply time keeps commit/diff/rebase from ever storing a
    // patch that setup would have to refuse. Links that merely ride along
    // from the archive never reach this: unchanged pairs produce no block,
    // deletes carry no new side, and a rename of an escape link still
    // re-creates it at the new path, so it refuses too.
    refuse_escaping_symlink_new_side(old_rel, new_rel, new_c);
    std::string out;
    // For adds and deletes the `diff --git` line repeats the live path on
    // both sides (like git); /dev/null appears only on the ---/+++ lines.
    std::string da = old_c ? diff_label("a", wid, old_rel) : "/dev/null";
    std::string db = new_c ? diff_label("b", wid, new_rel) : "/dev/null";
    if (!old_c)
        da = diff_label("a", wid, new_rel);
    if (!new_c)
        db = diff_label("b", wid, old_rel);
    out += "diff --git " + da + " " + db + "\n";
    // Frozen-mtime attribute header for the block's live path (the rename
    // destination when both sides exist, since that is the path the checkout
    // uses). Deleted blocks carry no attribute: the file is gone, and a
    // frozen entry for it dies with the block (deletion is an explicit op
    // that prunes the pin, so no warning there). Symlinks are skipped too —
    // freezing is a regular-file attribute — but a frozen path whose new
    // side is a symlink (a typechange in place, or a pending mv re-keyed to
    // a destination that is now a symlink; symlink flips never pair as
    // renames, so the add-block path covers that) loses its pin when this
    // patch replaces the stored one, so warn instead of dropping it
    // silently. Only callers that thread a frozen map (commit, rebase, the
    // uncommitted diff) can reach the warning.
    if (frozen && new_c) {
        std::string live = new_rel.empty() ? old_rel : new_rel;
        if (new_c->is_symlink) {
            if (frozen->count(live))
                warn("dropping the frozen mtime for '" + live +
                     "': the file is now a symlink");
        } else {
            auto it = frozen->find(live);
            if (it != frozen->end())
                out += kFrozenMtimeHeader + std::to_string(it->second) + "\n";
        }
    }
    std::string om = old_c ? mode_of(*old_c) : "";
    std::string nm = new_c ? mode_of(*new_c) : "";
    if (!old_c && new_c) {
        out += "new file mode " + nm + "\n";
    } else if (old_c && !new_c) {
        out += "deleted file mode " + om + "\n";
    } else if (om != nm) {
        out += "old mode " + om + "\n";
        out += "new mode " + nm + "\n";
    }
    if (rename) {
        out += "similarity index " + std::to_string(similarity) + "%\n";
        out += "rename from " + quote_git_path(old_rel) + "\n";
        out += "rename to " + quote_git_path(new_rel) + "\n";
    }
    // Binary (NUL-bearing) content travels as base64 `GIT binary patch`
    // literals, never as text hunks (unified diffs cannot carry NUL bytes).
    // Format (projeny-internal; git's own base85+deflate is not decoded):
    //   GIT binary patch
    //   literal <new-size>
    //   <base64 of the new bytes, 76 columns, zero lines when empty>
    //   <blank line>
    //   literal <old-size>
    //   <base64 of the old bytes, 76 columns, zero lines when empty>
    //   <blank line>
    // The new literal comes first (like git), so forward application writes
    // it and reverse detection compares against the old one. Base64 output
    // never contains spaces, so no content line collides with a `literal `,
    // `diff --git `, or marker line. Pure renames and mode-only changes of
    // binaries carry no payload (like git).
    {
        // Binary detection reads the content pointers (the same
        // whole-content NUL scan collect_into used to apply at read time):
        // a side is binary when it is a present regular file whose bytes
        // hold a NUL. Symlink sides never count (their target cannot hold
        // a NUL — collect_into refuses that — and links are never encoded
        // as binary literals).
        bool ob = old_c && !old_c->is_symlink &&
                  old_content->find(char(0)) != std::string::npos;
        bool nb = new_c && !new_c->is_symlink &&
                  new_content->find(char(0)) != std::string::npos;
        if (ob || nb) {
            // Equality compares the loaded bytes. Both sides in this branch
            // are regular files, so the old type check is implied: a pair
            // of equal contents with one side a symlink is impossible (the
            // symlink target cannot hold the NUL that put the regular side
            // in this branch).
            bool same_bytes = old_c && new_c && *old_content == *new_content;
            if (same_bytes) {
                // Pure rename or mode-only change of a binary: the mode and
                // rename lines above already describe it (no ---/+++/payload,
                // like git).
                return out;
            }
            auto emit_literal = [&](const std::string& bytes) {
                out += "literal " + std::to_string(bytes.size()) + "\n";
                std::string b64 = base64_encode(bytes);
                for (size_t i = 0; i < b64.size(); i += 76)
                    out += b64.substr(i, 76) + "\n";
                out += "\n";
            };
            out += "GIT binary patch\n";
            emit_literal(new_c ? *new_content : std::string());
            emit_literal(old_c ? *old_content : std::string());
            return out;
        }
    }
    if (!old_c || !new_c) {
        // Add/delete of an empty file carries no ---/+++/hunks (like git).
        FileLines fl = new_c ? entry_lines(*new_c, *new_content)
                             : entry_lines(*old_c, *old_content);
        if (fl.lines.empty())
            return out;
    }
    std::string minus = old_c ? quote_git_path("a/" + wid + "/" + old_rel) : "/dev/null";
    std::string plus = new_c ? quote_git_path("b/" + wid + "/" + new_rel) : "/dev/null";
    if (rename) {
        minus = quote_git_path("a/" + wid + "/" + old_rel);
        plus = quote_git_path("b/" + wid + "/" + new_rel);
    }
    // Mode-only change: no content hunks (like git).
    if (old_c && new_c &&
        entry_lines(*old_c, *old_content).lines ==
            entry_lines(*new_c, *new_content).lines &&
        ((old_c->is_symlink == new_c->is_symlink) &&
         entry_lines(*old_c, *old_content).ends_nl ==
             entry_lines(*new_c, *new_content).ends_nl)) {
        // Content identical: mode-only changes and pure renames emit no
        // hunks (like git). A fully identical pair should never reach here
        // (the caller skips it), so a header-only block is the fallback.
        return out;
    }
    out += "--- " + minus + "\n";
    out += "+++ " + plus + "\n";
    FileLines ofl = old_c ? entry_lines(*old_c, *old_content) : FileLines();
    FileLines nfl = new_c ? entry_lines(*new_c, *new_content) : FileLines();
    std::vector<Op> script = myers_lines(ofl.lines, nfl.lines);
    std::vector<Hunk> hunks = build_hunks(script, 3);
    for (auto& h : hunks) {
        char buf[128];
        snprintf(buf, sizeof(buf), "@@ -%ld,%ld +%ld,%ld @@", h.old_start,
                 h.old_count, h.new_start, h.new_count);
        out += buf;
        out += "\n";
        // Locate last old-side / new-side line for no-newline markers.
        long last_old = -1, last_new = -1;
        for (size_t k = 0; k < h.lines.size(); ++k) {
            if (h.lines[k].kind == ' ' || h.lines[k].kind == '-')
                last_old = (long)k;
            if (h.lines[k].kind == ' ' || h.lines[k].kind == '+')
                last_new = (long)k;
        }
        bool touch_old = old_c && (h.old_start + h.old_count ==
                                   (long)ofl.lines.size() + 1) &&
                         !ofl.lines.empty();
        // Insertion-only hunk at end (old_count==0, at EOF): old marker only
        // if the old file lacks newline AND the hunk has no old lines — git
        // omits it there; skip.
        if (h.old_count == 0)
            touch_old = false;
        bool touch_new = new_c && (h.new_start + h.new_count ==
                                   (long)nfl.lines.size() + 1) &&
                         !nfl.lines.empty();
        if (h.new_count == 0)
            touch_new = false;
        bool old_mark = touch_old && !ofl.ends_nl;
        bool new_mark = touch_new && !nfl.ends_nl;
        bool shared_single = old_mark && new_mark && last_old == last_new &&
                             last_old >= 0 && h.lines[(size_t)last_old].kind == ' ';
        for (size_t k = 0; k < h.lines.size(); ++k) {
            const Op& o = h.lines[k];
            if (o.kind == ' ' && o.line.empty()) {
                out += "\n"; // blank context like git (no leading space)
            } else {
                out += std::string(1, o.kind) + o.line + "\n";
            }
            if (shared_single && (long)k == last_old) {
                out += "\\ No newline at end of file\n";
            } else {
                if (old_mark && (long)k == last_old && !shared_single &&
                    (o.kind == ' ' || o.kind == '-'))
                    out += "\\ No newline at end of file\n";
                if (new_mark && (long)k == last_new && !shared_single &&
                    (o.kind == ' ' || o.kind == '+'))
                    out += "\\ No newline at end of file\n";
            }
        }
    }
    return out;
}

// Multiset line similarity 0..100 between two regular contents.
int line_similarity(const std::string& a, const std::string& b)
{
    FileLines fa = split_content(a);
    FileLines fb = split_content(b);
    if (fa.lines.empty() && fb.lines.empty())
        return 100;
    if (fa.lines.empty() || fb.lines.empty())
        return 0;
    std::unordered_multiset<std::string> setb(fb.lines.begin(), fb.lines.end());
    size_t common = 0;
    for (auto& l : fa.lines) {
        auto it = setb.find(l);
        if (it != setb.end()) {
            ++common;
            setb.erase(it);
        }
    }
    size_t denom = fa.lines.size() + fb.lines.size();
    return (int)(200 * common / denom);
}

struct Pending {
    std::string rel;
    Collected c;
};

// Fill size/hash/is_binary for every entry of `pend` by streaming each file
// once — no content is retained. Regular files: blake3 over the bytes plus
// a NUL scan (is_binary, the same whole-content predicate collect_into used
// to apply when it read everything at collect time); symlinks: blake3 over
// the link target (pairing compares targets like content, and the target is
// already in Collected). Read failures die with read_file_bytes' message.
// The diff runs this over its pending deletions and additions only — rename
// detection hashes both sides only when a deletion and an addition coexist,
// so a workdir holding gigabytes of untracked files with nothing deleted
// never reads a byte of them, and even when hashing does run it holds one
// 64 KiB chunk in memory at a time instead of every file's bytes.
void hash_pending(const std::string& root, std::vector<Pending>& pend)
{
    for (Pending& p : pend) {
        Collected& c = p.c;
        if (c.is_symlink) {
            // The target is already collected; hash it where it lives.
            c.size = c.content.size();
            blake3_hasher hasher;
            blake3_hasher_init(&hasher);
            if (!c.content.empty())
                blake3_hasher_update(&hasher, c.content.data(),
                                     c.content.size());
            blake3_hasher_finalize(&hasher, c.hash, BLAKE3_OUT_LEN);
            c.has_hash = true;
            continue;
        }
        std::string full = join_path(root, p.rel);
        int fd = open(full.c_str(), O_RDONLY);
        if (fd < 0)
            die("cannot read file '" + full + "': " + strerror(errno));
        blake3_hasher hasher;
        blake3_hasher_init(&hasher);
        char buf[65536];
        bool binary = false;
        uint64_t total = 0;
        for (;;) {
            ssize_t r = read(fd, buf, sizeof(buf));
            if (r < 0) {
                if (errno == EINTR)
                    continue;
                int e = errno;
                close(fd);
                die("cannot read file '" + full + "': " + strerror(e));
            }
            if (r == 0)
                break;
            blake3_hasher_update(&hasher, buf, (size_t)r);
            if (!binary && memchr(buf, 0, (size_t)r) != nullptr)
                binary = true;
            total += (uint64_t)r;
        }
        close(fd);
        blake3_hasher_finalize(&hasher, c.hash, BLAKE3_OUT_LEN);
        // The bytes actually read are the size the pairing prefilter
        // compares (equal to the stat size unless the file changed under
        // us, in which case the hash and the size stay consistent with
        // each other).
        c.size = total;
        c.is_binary = binary;
        c.has_hash = true;
    }
}

// Load one collected entry's content on demand: symlinks keep their (tiny)
// target in Collected, so it comes straight from there; regular files are
// read from disk transiently — the returned string dies at the caller's
// scope end, so the trees' contents never all live in memory at once. Read
// failures die with read_file_bytes' message. Emission and the similarity
// comparisons call this only for the handful of files they actually render
// or compare, so a tree of any size diffs at a flat memory cost.
std::string load_collected(const std::string& root, const std::string& rel,
                           const Collected& c)
{
    if (c.is_symlink)
        return c.content;
    return read_file_bytes(join_path(root, rel));
}

} // namespace

namespace {

// Forward declarations: the pending-aware differ below resolves pending
// rename sources through the committed patch, which needs the patch parser
// defined further down (same unnamed namespace, so these complete there).
struct PBlock;
std::vector<PBlock> parse_patch(const std::string& patch, const std::string& wid,
                                const std::string& treedir);

// Strictly parse a `frozen-mtime` header value: decimal digits only — no
// sign, no whitespace, no other characters, and no overflow. strtoull would
// silently clamp out-of-range values to ULLONG_MAX and map garbage to 0,
// which reads as "no header" and would silently disable the attribute.
// Dies otherwise.
uint64_t parse_frozen_mtime_value(const std::string& v)
{
    if (v.empty() || v.find_first_not_of("0123456789") != std::string::npos ||
        v.size() > 20)
        die("malformed frozen-mtime header '" + v +
            "' (expected a unix-epoch timestamp in seconds)");
    errno = 0;
    unsigned long long val = strtoull(v.c_str(), nullptr, 10);
    if (errno == ERANGE)
        die("malformed frozen-mtime header '" + v +
            "' (timestamp overflows 64 bits)");
    return (uint64_t)val;
}

std::vector<std::pair<std::string, std::string>> committed_rename_pairs(
    const std::string& patch, const std::string& wid);

} // namespace

// True when `rel` is `k` itself or lives under kept directory `k` — the
// same predicate commit and the pending-aware diff use for their keep
// lists (add/rm/mv take directories, so keep entries may name dirs).
// Exported (declared in vcs.h) so `commit`'s disappeared check shares it.
bool vcs_covers_keep_path(const std::vector<std::string>& keep,
                          const std::string& rel)
{
    for (const auto& k : keep) {
        if (k.empty())
            continue;
        if (rel == k)
            return true;
        if (rel.size() > k.size() && rel.compare(0, k.size(), k) == 0 &&
            rel[k.size()] == '/')
            return true;
    }
    return false;
}

bool vcs_delete_covered(
    const std::vector<std::string>& keep,
    const std::vector<std::pair<std::string, std::string>>* renames,
    const std::string& rel,
    const std::function<bool(const std::string&)>& counterpart_exists)
{
    for (const auto& k : keep) {
        if (k.empty())
            continue;
        if (rel == k)
            return true; // exact: a removal (or file rename source)
        if (!(rel.size() > k.size() &&
              rel.compare(0, k.size(), k) == 0 && rel[k.size()] == '/'))
            continue;
        // rel lives under k. Authoritative unless k is exactly a
        // pending rename source (a directory move).
        bool is_dir_move = false;
        if (renames) {
            for (const auto& rn : *renames) {
                if (rn.first != k)
                    continue;
                is_dir_move = true;
                std::string counterpart =
                    rn.second + rel.substr(k.size());
                if (counterpart_exists(counterpart))
                    return true; // moved with the directory
            }
        }
        if (!is_dir_move)
            return true;
    }
    // Only directory-move sources covered rel and none of them moved
    // this file: unregistered.
    return false;
}

// True for legacy scratch entries that must never be diffed or reported
// (left behind inside workdirs by older crashed runs; scratch now lives
// outside): ".projeny-tmp*" at the workdir root or under any directory.
bool vcs_is_scratch_rel(const std::string& rel)
{
    // The prefix compare covers ".projeny-tmp" itself and every suffix.
    if (rel.compare(0, 13, ".projeny-tmp") == 0)
        return true;
    if (rel.find("/.projeny-tmp") != std::string::npos)
        return true;
    return false;
}

std::string vcs_diff_trees_ex(const std::string& base_tree,
                              const std::string& workdir, const std::string& wid,
                              const VcsDiffOpts& opts)
{
    std::map<std::string, Collected> base, work;
    collect_into(base_tree, "", base, "base tree");
    collect_into(workdir, "", work, "workdir");
    bool warned_scratch = false;
    auto skip_scratch = [&](const std::string& rel) -> bool {
        if (vcs_is_scratch_rel(rel)) {
            if (!warned_scratch) {
                warn("ignoring stale '.projeny-tmp*' scratch entries inside the workdir");
                warned_scratch = true;
            }
            return true;
        }
        return false;
    };
    // Refined delete-side keep coverage. Callers pass a non-null
    // delete_keep (the null handling lives at the call sites: delete
    // blocks are kept, rename old sides are ok, and every missing base
    // file counts as disappeared). The rule lives in vcs_delete_covered;
    // this probe counts a moved file's counterpart as present when it
    // exists in the workdir OR is itself registered by the full keep list
    // (e.g. `projeny rm` after the move, or a further pending rename of
    // the moved-to path).
    auto delete_covered = [&](const std::string& rel) -> bool {
        return vcs_delete_covered(*opts.delete_keep, opts.forced_renames, rel,
                                  [&](const std::string& counterpart) {
                                      return work.count(counterpart) > 0 ||
                                             vcs_covers_keep_path(
                                                 *opts.delete_keep,
                                                 counterpart);
                                  });
    };
    // Partition.
    std::map<std::string, Collected> common_base, common_work;
    std::vector<Pending> deleted, added;
    for (auto& kv : base) {
        if (skip_scratch(kv.first))
            continue;
        auto it = work.find(kv.first);
        if (it == work.end())
            deleted.push_back({kv.first, kv.second});
        else {
            common_base[kv.first] = kv.second;
            common_work[kv.first] = it->second;
        }
    }
    for (auto& kv : work) {
        if (skip_scratch(kv.first))
            continue;
        if (base.find(kv.first) == base.end())
            added.push_back({kv.first, kv.second});
    }
    // Hash the pending sides for rename pairing. Pairing needs content
    // equality only between deletions and additions, and only when both
    // sets are non-empty (every pairing loop pairs one of each), so the
    // hash pass runs only then: a workdir holding gigabytes of untracked
    // files with nothing deleted never reads a byte of them. hash_pending
    // streams each file once and retains nothing, so even when hashing does
    // run it never holds more than one 64 KiB chunk of any file.
    if (!deleted.empty() && !added.empty()) {
        hash_pending(base_tree, deleted);
        hash_pending(workdir, added);
    }
    struct BlockJob {
        std::string sort_key;
        std::string text;
        char kind = 'm'; // 'm' modify/typechange, 'r' rename, 'd' delete, 'a' add
        std::string old_rel, new_rel; // rename sides (for keep filtering)
        // Rename sides' Collected pointers, kept for the keep filter's
        // degradation re-emissions. Invariant: every old_c points into
        // `deleted` (base-tree bytes) and every new_c into `added`
        // (workdir bytes), so a degraded re-emission loads the side it
        // renders from base_tree / workdir respectively (the Collected
        // holds no regular-file content anymore).
        const Collected* old_c = nullptr;
        const Collected* new_c = nullptr;
    };
    std::vector<BlockJob> jobs;
    // Modified in place.
    for (auto& kv : common_base) {
        const std::string& rel = kv.first;
        const Collected& ob = kv.second;
        const Collected& nw = common_work[rel];
        // The unchanged test works from stat data plus a streaming byte
        // compare, never from retained content: symlink-vs-symlink pairs
        // compare targets (symlinks keep theirs in Collected), a typechange
        // is never unchanged (as before), and regular-vs-regular pairs are
        // unchanged when the modes match, the sizes match, and the two
        // files hold identical bytes — exactly the verdict the old
        // whole-content comparison produced, at a flat memory cost.
        bool unchanged;
        if (ob.is_symlink != nw.is_symlink) {
            unchanged = false; // typechange: never unchanged
        } else if (ob.is_symlink) {
            unchanged = ob.content == nw.content && mode_of(ob) == mode_of(nw);
        } else {
            unchanged = mode_of(ob) == mode_of(nw) && ob.size == nw.size &&
                        !file_contents_differ(join_path(base_tree, rel),
                                              join_path(workdir, rel));
        }
        if (unchanged) {
            // Unchanged — except that a frozen path must still emit its
            // attribute: an attribute-only block (diff --git + frozen-mtime,
            // no ---/+++/hunks) keeps the header alive in a patch that commit
            // or rebase regenerates from scratch. Only the regenerate path
            // asks for this (frozen_attribute_blocks), so a clean checkout of
            // a frozen project still diffs empty.
            if (opts.frozen_attribute_blocks && opts.frozen_mtimes &&
                !nw.is_symlink && opts.frozen_mtimes->count(rel)) {
                // Even this header-only block needs both contents (the
                // mode-only test inside emit_block compares them), loaded
                // transiently and freed at scope end.
                std::string oc = load_collected(base_tree, rel, ob);
                std::string nc = load_collected(workdir, rel, nw);
                BlockJob j;
                j.sort_key = rel;
                j.text = emit_block(wid, rel, rel, &ob, &nw, &oc, &nc, false,
                                    0, opts.frozen_mtimes);
                jobs.push_back(std::move(j));
            }
            continue; // unchanged: identical pairs never reach emit_block
        }
        // A changed pair is about to be rendered: load both sides
        // transiently. The strings die at this scope end, so only one
        // modified file's worth of content is in memory at a time.
        std::string oc = load_collected(base_tree, rel, ob);
        std::string nc = load_collected(workdir, rel, nw);
        if (ob.is_symlink != nw.is_symlink) {
            // Typechange: emit as delete+add hunks in one block (mode lines
            // record the transition; hunks carry old->new content).
            BlockJob j;
            j.sort_key = rel;
            j.text = emit_block(wid, rel, rel, &ob, &nw, &oc, &nc, false, 0,
                                opts.frozen_mtimes);
            jobs.push_back(std::move(j));
            continue;
        }
        BlockJob j;
        j.sort_key = rel;
        j.text = emit_block(wid, rel, rel, &ob, &nw, &oc, &nc, false, 0,
                            opts.frozen_mtimes);
        jobs.push_back(std::move(j));
    }
    // Rename detection: forced (pending-op) pairs first, then exact
    // content matches, then similar pairs (>50%).
    std::vector<bool> used_d(deleted.size(), false), used_a(added.size(), false);
    struct Rename {
        size_t di, ai;
        int sim;
    };
    std::vector<Rename> chosen;
    if (opts.forced_renames && !opts.forced_renames->empty()) {
        // Pending `projeny mv` pairs pair up before any content guesswork:
        // a move must render as a rename even when the moved file's content
        // diverged beyond the similarity threshold, and it must win the
        // pairing when several same-content files changed hands at once.
        // Committed rename blocks, parsed once, for resolving a pending
        // source backwards to a base-tree path: commit diffs the raw
        // archive, which predates the committed renames, so a pending
        // rename of an already-committed rename names no base path until
        // unwound. Empty (the expected tree of a fresh setup already
        // contains the committed renames): sources resolve directly.
        std::vector<std::pair<std::string, std::string>> committed;
        if (opts.committed_patch && !opts.committed_patch->empty())
            committed = committed_rename_pairs(*opts.committed_patch, wid);
        // A map key names a directory when some file lives under it (the
        // maps hold file entries only; keys are sorted, so everything
        // under `rel/` is one contiguous range).
        auto is_dir_key = [](const std::map<std::string, Collected>& m,
                             const std::string& rel) -> bool {
            std::string pfx = rel + "/";
            auto it = m.lower_bound(pfx);
            return it != m.end() && it->first.compare(0, pfx.size(), pfx) == 0;
        };
        std::unordered_map<std::string, size_t> didx, aidx;
        for (size_t i = 0; i < deleted.size(); ++i)
            didx.emplace(deleted[i].rel, i);
        for (size_t j = 0; j < added.size(); ++j)
            aidx.emplace(added[j].rel, j);
        // Resolve `s` backwards through committed renames (a from -> to
        // block with to == s replaces s by from) until it names a
        // base-tree path; "" when unresolvable (e.g. the source was itself
        // committed-added, so no base path backs it and no delete side is
        // needed — the add side is settled by the keep filtering). Cycles
        // cannot occur in a projeny-generated patch; guarded anyway.
        auto resolve_to_base = [&](const std::string& start) -> std::string {
            std::string s = start;
            std::unordered_set<std::string> seen;
            seen.insert(s);
            while (!base.count(s) && !is_dir_key(base, s)) {
                bool advanced = false;
                for (const auto& cp : committed) {
                    if (cp.second == s) {
                        s = cp.first;
                        advanced = true;
                        break;
                    }
                }
                if (!advanced || !seen.insert(s).second)
                    return "";
            }
            return s;
        };
        // Pair one (source, destination): both sides must still be
        // pending, and a symlink flip is not a rename (typechanges are
        // their own thing, like the in-place case). Regular non-binary
        // pairs show their real similarity; everything else displays 100.
        auto try_pair = [&](const std::string& s, const std::string& d) {
            auto di = didx.find(s);
            if (di == didx.end())
                return;
            auto ai = aidx.find(d);
            if (ai == aidx.end())
                return;
            if (used_d[di->second] || used_a[ai->second])
                return;
            const Collected& oc = deleted[di->second].c;
            const Collected& nc = added[ai->second].c;
            if (oc.is_symlink != nc.is_symlink)
                return;
            int sim = 100;
            if (!oc.is_symlink && !oc.is_binary && !nc.is_binary) {
                // The is_binary flags are authoritative here: a found pair
                // implies both sets were non-empty, so the hash pass ran.
                // The similarity reads both contents transiently, in the
                // same (old, new) argument order as before.
                std::string occ =
                    load_collected(base_tree, deleted[di->second].rel, oc);
                std::string ncc =
                    load_collected(workdir, added[ai->second].rel, nc);
                sim = line_similarity(occ, ncc);
            }
            used_d[di->second] = true;
            used_a[ai->second] = true;
            chosen.push_back({di->second, ai->second, sim});
        };
        for (const auto& fr : *opts.forced_renames) {
            std::string s = resolve_to_base(fr.first);
            if (s.empty())
                continue; // no base path: nothing to pair (no delete side)
            if (is_dir_key(base, s) && is_dir_key(work, fr.second)) {
                // Directory move: pair every base file under the source
                // dir with the same relative path under the destination
                // (files the move dropped or replaced stay unpaired).
                std::string pfx = s + "/";
                for (auto it = base.lower_bound(pfx);
                     it != base.end() &&
                     it->first.compare(0, pfx.size(), pfx) == 0; ++it) {
                    try_pair(it->first, fr.second + it->first.substr(s.size()));
                }
            } else {
                try_pair(s, fr.second);
            }
        }
    }
    std::vector<Rename> renames;
    for (size_t i = 0; i < deleted.size(); ++i) {
        for (size_t j = 0; j < added.size(); ++j) {
            if (deleted[i].c.is_symlink != added[j].c.is_symlink)
                continue;
            // Content equality, prefilters first. The hash pass filled
            // size/hash on both sides (this loop only runs when both sets
            // are non-empty, and the die below is the guard for an
            // impossible state): sizes are free, the 32-byte hash avoids
            // reading, and only pairs that pass both are CONFIRMED with
            // real bytes — symlinks compare their targets (kept in
            // Collected) and regular files are stream-compared — so the
            // pairing predicate stays exactly "content equality" as before,
            // with the hash as a prefilter that avoids reading the files.
            if (!deleted[i].c.has_hash || !added[j].c.has_hash)
                die("internal: unhashed entry reached rename pairing");
            if (deleted[i].c.size != added[j].c.size)
                continue;
            if (memcmp(deleted[i].c.hash, added[j].c.hash, 32) != 0)
                continue;
            bool equal;
            if (deleted[i].c.is_symlink) {
                equal = deleted[i].c.content == added[j].c.content;
            } else {
                equal = !file_contents_differ(
                    join_path(base_tree, deleted[i].rel),
                    join_path(workdir, added[j].rel));
            }
            if (equal)
                renames.push_back({i, j, 100});
        }
    }
    // Greedy exact pairing in sorted order for determinism.
    std::sort(renames.begin(), renames.end(), [&](const Rename& x, const Rename& y) {
        if (deleted[x.di].rel != deleted[y.di].rel)
            return deleted[x.di].rel < deleted[y.di].rel;
        return added[x.ai].rel < added[y.ai].rel;
    });
    for (auto& r : renames) {
        if (!used_d[r.di] && !used_a[r.ai]) {
            used_d[r.di] = true;
            used_a[r.ai] = true;
            chosen.push_back(r);
        }
    }
    // Similarity pairing for the rest (regular files only). Two passes over
    // the SAME candidate set the single loop used to walk: pass 1 computes
    // the similarities (each ADDED file is loaded once for all of its
    // deleted counterparts instead of once per deleted candidate, and each
    // deleted text candidate is loaded once into a cache — bounded by the
    // tracked base tree, exactly what the pre-streaming engine kept in RAM
    // for the whole diff); pass 2 walks the original i-major/j-major order
    // and pushes the candidates in EXACTLY the sequence the original loop
    // pushed them, because the sort below is UNSTABLE and its tie behavior
    // depends on that input order.
    struct Cand {
        size_t di, ai;
        int sim;
    };
    std::vector<Cand> cands;
    // No added text candidate, no similarity comparison: skip every load
    // (the old engine kept both contents in RAM regardless).
    bool any_added_cand = false;
    for (size_t j = 0; j < added.size(); ++j) {
        if (!used_a[j] && !added[j].c.is_symlink && !added[j].c.is_binary) {
            any_added_cand = true;
            break;
        }
    }
    if (any_added_cand && !deleted.empty()) {
        // One transient load per deleted text candidate, cached for the
        // whole pass: the deleted side is the tracked base tree, so this
        // cache is bounded by it (and smaller than what the old engine
        // retained for every tree at once). The !deleted.empty() guard
        // makes the no-deletions case skip every load outright: the pass
        // compares added files against deleted candidates, so with no
        // deletions it can never produce a candidate — and without the
        // hash pass (which also needs a deletion to be worth running) the
        // added sides' is_binary flags are unfilled, so the candidate scan
        // would treat every untracked binary as text and read it whole.
        // Setup's re-setup of a built checkout (gigabytes of untracked
        // files, nothing deleted) hits exactly that shape.
        std::vector<std::string> dcontent(deleted.size());
        for (size_t i = 0; i < deleted.size(); ++i) {
            const Collected& c = deleted[i].c;
            if (used_d[i] || c.is_symlink || c.is_binary)
                continue;
            dcontent[i] = load_collected(base_tree, deleted[i].rel, c);
        }
        // Pass 1, added-major: each added file is loaded once and compared
        // against every deleted candidate (same line_similarity argument
        // order — old content first — as before). Only sims worth pairing
        // are remembered, keyed by (deleted index, added index).
        std::map<std::pair<size_t, size_t>, int> sims;
        for (size_t j = 0; j < added.size(); ++j) {
            if (used_a[j] || added[j].c.is_symlink || added[j].c.is_binary)
                continue;
            std::string acontent =
                load_collected(workdir, added[j].rel, added[j].c);
            for (size_t i = 0; i < deleted.size(); ++i) {
                if (used_d[i] || deleted[i].c.is_symlink ||
                    deleted[i].c.is_binary)
                    continue;
                int sim = line_similarity(dcontent[i], acontent);
                if (sim >= 50)
                    sims[{i, j}] = sim;
            }
        }
        // Pass 2, deleted-major: the original loop's exact order, so the
        // unstable sort's tie resolution is unchanged.
        for (size_t i = 0; i < deleted.size(); ++i) {
            if (used_d[i] || deleted[i].c.is_symlink || deleted[i].c.is_binary)
                continue;
            for (size_t j = 0; j < added.size(); ++j) {
                if (used_a[j] || added[j].c.is_symlink || added[j].c.is_binary)
                    continue;
                auto it = sims.find({i, j});
                if (it == sims.end())
                    continue;
                cands.push_back({i, j, it->second});
            }
        }
    }
    std::sort(cands.begin(), cands.end(), [](const Cand& x, const Cand& y) {
        return x.sim > y.sim;
    });
    for (auto& c : cands) {
        if (!used_d[c.di] && !used_a[c.ai]) {
            used_d[c.di] = true;
            used_a[c.ai] = true;
            chosen.push_back({c.di, c.ai, c.sim});
        }
    }
    for (auto& r : chosen) {
        const std::string& orel = deleted[r.di].rel;
        const std::string& nrel = added[r.ai].rel;
        const Collected& ob = deleted[r.di].c;
        const Collected& nw = added[r.ai].c;
        // Both sides' contents are loaded transiently: a rename block can
        // carry text hunks or binary literals, so emission needs them, but
        // they die at this scope end.
        std::string obc = load_collected(base_tree, orel, ob);
        std::string nwc = load_collected(workdir, nrel, nw);
        BlockJob j;
        j.sort_key = nrel;
        j.kind = 'r';
        j.old_rel = orel;
        j.new_rel = nrel;
        j.old_c = &ob;
        j.new_c = &nw;
        j.text = emit_block(wid, orel, nrel, &ob, &nw, &obc, &nwc, true,
                            r.sim, opts.frozen_mtimes);
        jobs.push_back(std::move(j));
    }
    for (size_t i = 0; i < deleted.size(); ++i) {
        if (used_d[i])
            continue;
        // Delete blocks DO carry the old content (as hunks or a binary
        // literal), so the load is required — bounded by the tracked base
        // tree, which is what the old engine kept in RAM anyway.
        std::string old_content =
            load_collected(base_tree, deleted[i].rel, deleted[i].c);
        BlockJob j;
        j.sort_key = deleted[i].rel;
        j.kind = 'd';
        j.old_rel = deleted[i].rel;
        j.old_c = &deleted[i].c;
        j.text = emit_block(wid, deleted[i].rel, "", &deleted[i].c, nullptr,
                            &old_content, nullptr, false, 0,
                            opts.frozen_mtimes);
        jobs.push_back(std::move(j));
    }
    // Probe EVERY regular-file add before any add-side die, whatever the
    // caller plans to do with the blocks. HEAD's plain diff read every
    // file's bytes at collect time and died loudly on an unreadable regular
    // file no matter which caller ran the diff or what the caller planned
    // to do with the blocks; stat-only collection removed the only reader
    // such a file had, and a diff that quietly drops a file it could not
    // read turns a loud error into a silent wrong report. The probe
    // preserves both the die and its ORDER: it runs before the escape-
    // symlink refusals in the add loop below, keeping HEAD's
    // collect-then-emit ordering where a readability die always preceded
    // any add-side refusal — which is why the covered adds (kept because a
    // pending op registered them) probe too, even though their own content
    // load below dies identically: without the probe, a later-sorted
    // covered unreadable regular file would die AFTER an earlier-sorted
    // untracked escape symlink's refusal, reversing the order HEAD's
    // collect established. Adds that will be omitted need the probe (they
    // would otherwise vanish silently) and adds that will be emitted need
    // it for the ordering alone; either way the cost is one open() per
    // added regular file — zero content reads, so a built checkout's junk
    // still costs only syscalls — and a permission-denied regular file dies
    // with read_file_bytes' exact message, exactly like HEAD's collect did.
    // Rename-consumed adds stay unprobed: they exist only when something
    // was deleted, and with a deletion in the air the hash pass has already
    // streamed every add (open + full read, dying with this exact message
    // on an unreadable one) before this probe could run, so re-opening them
    // here would only double-open files the hash pass already streamed;
    // with nothing deleted, no add can be rename-consumed (no deleted side
    // to pair), so the skip never hides a live file. Only regular files are
    // probed: HEAD never opened a symlink (its target was read with
    // readlink) or a directory (its children are their own entries), so
    // those must not die here either; a file that vanished or changed type
    // since collection is the same mid-run race class as the stat data the
    // collect already recorded. One hole remains, deliberately: a file that
    // opens but fails mid-read cannot be probed without reading it —
    // hardware-class, not reproducible by caller shape — and the emit/load
    // paths keep HEAD's die for the reads they make.
    for (size_t j = 0; j < added.size(); ++j) {
        if (used_a[j])
            continue; // rename-paired: the hash pass already streamed them
        std::string full = join_path(workdir, added[j].rel);
        struct stat st;
        if (lstat(full.c_str(), &st) != 0 || !S_ISREG(st.st_mode))
            continue;
        int fd = open(full.c_str(), O_RDONLY);
        if (fd < 0)
            die("cannot read file '" + full + "': " + strerror(errno));
        close(fd);
    }
    for (size_t j = 0; j < added.size(); ++j) {
        if (used_a[j])
            continue;
        // The escape refusal must fire even for adds that will be omitted:
        // today the refusal runs inside emit_block, and emission happened
        // before the keep filter dropped a block, so an untracked escape
        // symlink died at diff time regardless of the keep lists. Preserve
        // that exactly: refuse first, omit second.
        refuse_escaping_symlink_new_side("", added[j].rel, &added[j].c);
        bool covered =
            opts.add_keep && vcs_covers_keep_path(*opts.add_keep, added[j].rel);
        if (opts.omit_untracked_add_blocks && !covered) {
            // Omitted add: record its path (sorted/uniqued below) and read
            // nothing — this is the whole point of the flag. The later keep
            // filter would have dropped this block anyway (with add_keep
            // non-null, !covered is exactly its add-drop predicate); with
            // add_keep null every unpaired add lands here.
            if (opts.untracked_adds)
                opts.untracked_adds->push_back(added[j].rel);
            continue;
        }
        // The add block is being rendered: load its content transiently.
        std::string content =
            load_collected(workdir, added[j].rel, added[j].c);
        BlockJob b;
        b.sort_key = added[j].rel;
        b.kind = 'a';
        b.new_rel = added[j].rel;
        b.new_c = &added[j].c;
        b.text = emit_block(wid, "", added[j].rel, nullptr, &added[j].c,
                            nullptr, &content, false, 0, opts.frozen_mtimes);
        jobs.push_back(std::move(b));
    }
    // Keep-list filtering (pending-aware callers only: both pointers null
    // keeps every block, which is what the plain tree diff must do). An
    // untracked anything (text, symlink, or binary) is dropped; an
    // unregistered deletion is dropped; a rename stands only when its
    // covered sides justify it, degrading to the surviving side's
    // delete/add so the tracked half of the move is still recorded —
    // unless degrade_partially_covered_renames is false, which keeps
    // every rename whole, exactly like the null-keep plain diff that
    // callers such as setup historically ran (see VcsDiffOpts).
    if (opts.add_keep || opts.delete_keep) {
        std::vector<BlockJob> kept;
        kept.reserve(jobs.size());
        for (BlockJob& j : jobs) {
            if (j.kind == 'a' && opts.add_keep &&
                !vcs_covers_keep_path(*opts.add_keep, j.new_rel))
                continue; // untracked add: leave it out, like git
            if (j.kind == 'd' && opts.delete_keep &&
                !delete_covered(j.old_rel))
                continue; // unregistered deletion: not part of this diff
            if (j.kind == 'r' && (opts.add_keep || opts.delete_keep) &&
                opts.degrade_partially_covered_renames) {
                bool o_ok =
                    !opts.delete_keep || delete_covered(j.old_rel);
                bool n_ok =
                    !opts.add_keep ||
                    vcs_covers_keep_path(*opts.add_keep, j.new_rel);
                if (!o_ok && !n_ok)
                    continue; // neither side tracked: drop the move
                if (!n_ok) {
                    // Only the old side is tracked: render as a delete.
                    // Re-emit with the old side's content loaded transiently
                    // (old_c points into `deleted`, so the bytes come from
                    // base_tree — see the BlockJob invariant).
                    std::string degraded =
                        load_collected(base_tree, j.old_rel, *j.old_c);
                    j.text = emit_block(wid, j.old_rel, "", j.old_c, nullptr,
                                        &degraded, nullptr, false, 0,
                                        opts.frozen_mtimes);
                    j.sort_key = j.old_rel;
                    j.kind = 'd';
                } else if (!o_ok) {
                    // Only the new side is tracked: render as an add.
                    // Re-emit with the new side's content loaded transiently
                    // (new_c points into `added`, so the bytes come from the
                    // workdir). Degraded adds are not pure adds: they ride a
                    // rename whose surviving side justifies the block, so
                    // omit_untracked_add_blocks does not touch them — the
                    // keep filter's own decision stands, unchanged.
                    std::string degraded =
                        load_collected(workdir, j.new_rel, *j.new_c);
                    j.text = emit_block(wid, "", j.new_rel, nullptr, j.new_c,
                                        nullptr, &degraded, false, 0,
                                        opts.frozen_mtimes);
                    j.kind = 'a';
                }
            }
            kept.push_back(std::move(j));
        }
        jobs.swap(kept);
    }
    // Authoritative disappearance list: base-tree files missing from the
    // workdir and not covered by the delete keep list. Collected from the
    // trees themselves rather than the blocks, so content-based rename
    // pairing can never attribute a disappearance to the wrong source.
    // With a null delete_keep, nothing counts as registered (callers that
    // ask for disappearances without filtering are telling the truth);
    // with one, the refined predicate decides (a directory move covers
    // its inner files only when they moved with it).
    if (opts.disappeared) {
        for (const auto& kv : base) {
            if (skip_scratch(kv.first))
                continue;
            if (work.count(kv.first))
                continue;
            if (opts.delete_keep && delete_covered(kv.first))
                continue;
            opts.disappeared->push_back(kv.first);
        }
        std::sort(opts.disappeared->begin(), opts.disappeared->end());
        opts.disappeared->erase(
            std::unique(opts.disappeared->begin(), opts.disappeared->end()),
            opts.disappeared->end());
    }
    // The omitted adds, in the same normalized form as `disappeared`:
    // sorted and uniqued before return (the diff walks `added` in sorted
    // map order, so duplicates cannot occur today, but the invariant is the
    // caller's to rely on).
    if (opts.untracked_adds) {
        std::sort(opts.untracked_adds->begin(), opts.untracked_adds->end());
        opts.untracked_adds->erase(
            std::unique(opts.untracked_adds->begin(),
                        opts.untracked_adds->end()),
            opts.untracked_adds->end());
    }
    std::sort(jobs.begin(), jobs.end(), [](const BlockJob& x, const BlockJob& y) {
        return x.sort_key < y.sort_key;
    });
    std::string out;
    for (auto& j : jobs)
        out += j.text;
    return out;
}

std::string vcs_diff_trees(const std::string& base_tree, const std::string& workdir,
                           const std::string& wid)
{
    // Plain tree diff: every pending-aware behavior is keyed off a null
    // option pointer, so this must stay byte-identical to the pre-ex
    // implementation (2-dir diff, setup's U-diff, and rebase rely on it).
    VcsDiffOpts opts;
    return vcs_diff_trees_ex(base_tree, workdir, wid, opts);
}

std::string vcs_emit_add_block(const std::string& wid, const std::string& tree_root,
                               const std::string& rel)
{
    // Collect just `rel` (one entry for a regular file or symlink) and
    // re-materialize the exact block the pending-aware diff emits for an
    // unpaired add: /dev/null old side, live-path labels, "new file mode",
    // and the same content encoding (text hunks or a base64 binary
    // literal). The escape-symlink refusal fires inside emit_block — the
    // same die the diff's add emission dies with — and an unsupported file
    // type dies in collect_into ("untracked file"), exactly like the diff's
    // own walk. Regular-file content is loaded transiently; symlink sides
    // point straight at the Collected's target.
    std::map<std::string, Collected> one;
    collect_into(tree_root, rel, one, "untracked file");
    auto it = one.find(rel);
    if (it == one.end())
        die("internal: vcs_emit_add_block collected no single entry for '" +
            rel + "'");
    const Collected& c = it->second;
    if (c.is_symlink)
        return emit_block(wid, "", rel, nullptr, &c, nullptr, &c.content,
                          false, 0, nullptr);
    std::string content = read_file_bytes(join_path(tree_root, rel));
    return emit_block(wid, "", rel, nullptr, &c, nullptr, &content, false, 0,
                      nullptr);
}

std::string vcs_emit_add_block_header(const std::string& wid,
                                      const std::string& tree_root,
                                      const std::string& rel)
{
    // The header of the pure-add block, without the content region: collect
    // just `rel` (stat-only for a regular file — no byte of any file is
    // read here, not even a binary probe, since binary-ness only decides
    // the payload region this never builds; a symlink reads only its link
    // target), refuse escape links (the same die emit_block would fire, and
    // the diff already refused escape links before omitting the add — belt
    // and braces), then the two lines emit_block begins every pure-add
    // block with: the `diff --git` line, where the null old side makes both
    // labels name the live path (like git), followed by the `new file mode`
    // line. What follows in a full block — ---/+++/hunks for text, the
    // `GIT binary patch` literal for binary, nothing for an empty file, the
    // target hunks for a symlink — is payload the report's consumer never
    // reads, so it is never built. See vcs.h for the consumer contract and
    // the header-only rule (block appliers keep vcs_emit_add_block).
    std::map<std::string, Collected> one;
    collect_into(tree_root, rel, one, "untracked file");
    auto it = one.find(rel);
    if (it == one.end())
        die("internal: vcs_emit_add_block_header collected no single entry "
            "for '" + rel + "'");
    const Collected& c = it->second;
    refuse_escaping_symlink_new_side("", rel, &c);
    return "diff --git " + diff_label("a", wid, rel) + " " +
           diff_label("b", wid, rel) + "\n" +
           "new file mode " + mode_of(c) + "\n";
}

namespace {

// ---- Patch parsing (raw split; '\r' preserved in content) ----

struct PHunkLine {
    char op; // ' ', '-', '+'
    std::string text;
};

struct PHunk {
    long old_start = 1, old_count = 0, new_start = 1, new_count = 0;
    std::vector<PHunkLine> lines;
    bool old_no_nl = false;
    bool new_no_nl = false;
};

struct PBlock {
    // Workdir-relative paths (wid stripped); has_old/has_new false for /dev/null.
    std::string old_rel, new_rel;
    bool has_old = false, has_new = false;
    // Plain-block bookkeeping for the GNU patch -p1 fallback: is_plain
    // marks a block that started at a `--- ` label (no diff --git line),
    // and the *_strippable flags mark sides whose label carried no a/,
    // b/, or workdir prefix, so the resolved rel is the raw label path
    // and a one-component strip remains available when the tree shows
    // the raw path is not there (see resolve_plain_strips).
    bool is_plain = false;
    bool old_strippable = false, new_strippable = false;
    bool is_rename = false;
    std::string rename_from, rename_to;
    std::string old_mode, new_mode; // "" if absent
    // Frozen-mtime attribute (unix-epoch seconds) from the `frozen-mtime`
    // extended header. 0 means "no header" (the sentinel vcs_frozen_mtimes
    // and emit_block test for), so an archive mtime of epoch-0 can never be
    // frozen — practically impossible, and treated as absent if it ever
    // appears in a patch.
    uint64_t frozen_mtime = 0;
    bool is_new = false, is_deleted = false;
    bool is_binary = false;
    // Binary payload (projeny base64 `GIT binary patch` literals): the first
    // literal is the new bytes, the second the old bytes. binary_has_payload
    // is false for `Binary files ... differ` stanzas and foreign (git
    // base85/deflate) sections our decoder rejects: those blocks fail
    // cleanly at apply time (merge conflict), never die and never apply.
    bool binary_has_payload = false;
    std::string bin_old;
    std::string bin_new;
    bool is_combined = false; // "diff --cc"/"diff --combined" (unsupported)
    std::string header_line;  // raw first line of the block (for diagnostics)
    std::string raw;          // raw block text including trailing newline
    std::vector<PHunk> hunks;
    bool old_no_nl_file = false, new_no_nl_file = false;
    std::string git_a, git_b; // raw sides from diff --git (for fallback)
};

// Strip one trailing '\r' for metadata prefix tests (content untouched).
std::string no_cr(const std::string& l)
{
    if (!l.empty() && l.back() == '\r')
        return l.substr(0, l.size() - 1);
    return l;
}

// Reject patch member paths that would escape the tree, exactly like tar
// unpack validation (tree.cc check_archive_members_safe): absolute paths and
// any ".." component die outright. Called after a/b + wid stripping, so an
// attacker label like "a/<wid>/../../etc/evil" (which strips to
// "../../etc/evil") dies here before anything is written: join_path()
// concatenates blindly, so a ".." rel would resolve outside treedir at the
// OS level. Runs at parse time, i.e. before any block is applied, so a
// malicious patch is refused without touching the tree.
void check_patch_member_path(const std::string& orig_label,
                             const std::string& rel)
{
    // An empty rel (or ".") means the label stripped down to the workdir
    // root itself (e.g. "a/<wid>" or "a/<wid>/." with wid <wid>):
    // join_path(treedir, rel) would then target the tree directory, not a
    // member. Refuse it exactly like an escape — there is no legitimate
    // file patch against the root.
    if (rel.empty() || rel == ".")
        die("patch member path '" + orig_label +
            "' resolves to the tree root; refusing (path traversal)");
    if (rel[0] == '/')
        die("patch member path '" + orig_label +
            "' is absolute; refusing (path traversal)");
    size_t i = 0;
    while (i <= rel.size()) {
        size_t j = rel.find('/', i);
        std::string comp =
            (j == std::string::npos) ? rel.substr(i) : rel.substr(i, j - i);
        if (comp == "..")
            die("patch member path '" + orig_label +
                "' contains '..'; refusing (path traversal)");
        if (j == std::string::npos)
            break;
        i = j + 1;
    }
}

// Map a ---/+++/diff--git label to workdir-relative form. Sets *missing for
// /dev/null. Strips one a/ or b/ component, then the wid component.
// Dies on absolute or ".."-carrying results (see check_patch_member_path).
std::string label_to_rel(const std::string& lab, const std::string& wid,
                         bool* missing)
{
    std::string u = unquote_git_path(lab);
    if (u == "/dev/null") {
        *missing = true;
        return "";
    }
    *missing = false;
    if (u.compare(0, 2, "a/") == 0 || u.compare(0, 2, "b/") == 0)
        u = u.substr(2);
    else if (u == "a" || u == "b")
        u = "";
    if (!wid.empty()) {
        if (u == wid)
            u = "";
        else if (u.compare(0, wid.size() + 1, wid + "/") == 0)
            u = u.substr(wid.size() + 1);
    }
    check_patch_member_path(lab, u);
    return u;
}

void split_label_stamp_raw(const std::string& p, std::string* body,
                           std::string* stamp)
{
    size_t tab = p.find('\t');
    if (tab == std::string::npos) {
        *body = p;
        *stamp = "";
    } else {
        *body = p.substr(0, tab);
        *stamp = p.substr(tab); // the tab itself stays at stamp's front
    }
}

// True when a plain block's label named its path with no a/, b/, or
// workdir prefix, so label_to_rel stripped nothing: the rel is the raw
// label path, and a one-component strip (GNU `patch -p1` fallback)
// remains available if the tree shows the raw path is not there.
bool plain_side_strippable(const std::string& body, const std::string& wid)
{
    std::string u = unquote_git_path(body);
    if (u == "/dev/null")
        return false;
    if (u.compare(0, 2, "a/") == 0 || u.compare(0, 2, "b/") == 0)
        return false;
    if (!wid.empty() &&
        (u == wid || u.compare(0, wid.size() + 1, wid + "/") == 0))
        return false;
    return true;
}

// Days since 1970-01-01 for a proleptic-Gregorian civil date (Howard
// Hinnant's days_from_civil). Needed because an epoch stamp rendered in a
// zone west of UTC carries the previous day's wall date ("1969-12-31
// 16:00:00 -0800").
static long long days_from_civil(long long y, long long mo, long long d)
{
    y -= mo <= 2;
    long long era = (y >= 0 ? y : y - 399) / 400;
    long long yoe = y - era * 400;                                    // [0, 399]
    long long doy = (153 * (mo + (mo > 2 ? -3 : 9)) + 2) / 5 + d - 1;  // [0, 365]
    long long doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;            // [0, 146096]
    return era * 146097 + doe - 719468;
}

// True for a GNU diff timestamp stamp naming the epoch: the convention
// `diff -N` uses to mark the side of an add/delete block that does not
// exist ("1970-01-01 00:00:00.000000000 +0000"; GNU patch reads the same
// stamps to decide that a file a patch empties should be removed, and
// that a patch whose old side names the epoch creates the file). The
// stamp is what follows the tab of a ---/+++ label, e.g.
// "1970-01-01 00:00:00.000000000 +0000" — split_label_stamp_raw keeps
// that tab at the front. GNU diff renders that stamp in the LOCAL zone,
// so on a host west of UTC the epoch carries the previous day's wall
// date ("1969-12-31 16:00:00.000000000 -0800"); any spelling whose
// instant — the wall time read in the zone the offset names, or UTC when
// no offset is present — is the epoch is accepted, matching GNU patch.
// Any parse failure (an asctime-style stamp, trailing junk, a missing
// field) returns false: the side then reads as existing, which is what a
// stamp we do not understand should mean. git and projeny patches never
// carry timestamp stamps, so this only ever fires on GNU-style input.
bool stamp_is_epoch(const std::string& stamp)
{
    size_t b = stamp.find_first_not_of(" \t");
    if (b == std::string::npos)
        return false;
    const char* p = stamp.c_str() + b;
    int y = 0, mo = 0, d = 0, h = 0, mi = 0, s = 0;
    int consumed = 0;
    // ISO form: "YYYY-MM-DD HH:MM:SS" (GNU then appends ".<nanoseconds>").
    if (sscanf(p, "%d-%d-%d %d:%d:%d%n", &y, &mo, &d, &h, &mi, &s,
               &consumed) != 6)
        return false;
    p += consumed;
    if (*p == '.') { // fractional seconds: '.' plus one or more digits
        ++p;
        if (*p < '0' || *p > '9')
            return false;
        while (*p >= '0' && *p <= '9')
            ++p;
    }
    while (*p == ' ' || *p == '\t')
        ++p;
    long long off = 0; // no offset means the wall time already reads as UTC
    if (*p == '+' || *p == '-') {
        char sign = *p;
        ++p;
        if (p[0] < '0' || p[0] > '9' || p[1] < '0' || p[1] > '9')
            return false;
        int oh = (p[0] - '0') * 10 + (p[1] - '0');
        p += 2;
        if (*p == ':')
            ++p; // tolerate the "+HH:MM" spelling next to GNU's "+HHMM"
        if (p[0] < '0' || p[0] > '9' || p[1] < '0' || p[1] > '9')
            return false;
        int om = (p[0] - '0') * 10 + (p[1] - '0');
        p += 2;
        if (*p != '\0' && *p != ' ' && *p != '\t')
            return false; // trailing junk: not a stamp we claim to read
        off = (long long)oh * 3600 + (long long)om * 60;
        if (sign == '-')
            off = -off;
    } else if (*p != '\0') {
        return false;
    }
    // The stamp names an instant: the wall time in the zone the offset
    // names (no offset means UTC). Accept exactly the one instant that is
    // the epoch; the wall date may roll over in either direction.
    long long total = days_from_civil(y, mo, d) * 86400LL +
        (long long)h * 3600 + (long long)mi * 60 + s - off;
    return total == 0;
}

// True when every hunk of a block is shaped like a file creation (old side
// empty: `@@ -0,0 +N ...`). GNU diff -N's epoch stamp decides existence
// only for hunks shaped like this: an epoch mtime on a REAL file makes a
// plain `diff -u` stamp that modify's old side with the epoch too, and GNU
// patch still applies such a patch as a modify (calibrated against patch
// 2.7.6), so the stamp alone must never turn a side missing.
bool hunks_say_created(const std::vector<PHunk>& hunks)
{
    if (hunks.empty())
        return true;
    for (const PHunk& h : hunks)
        if (h.old_count != 0)
            return false;
    return true;
}

// The removal-side counterpart: every hunk's new side empty
// (`@@ -N +0,0 @@`), the shape of a file deletion.
bool hunks_say_removed(const std::vector<PHunk>& hunks)
{
    if (hunks.empty())
        return true;
    for (const PHunk& h : hunks)
        if (h.new_count != 0)
            return false;
    return true;
}

bool parse_hunk_header(const std::string& line, long* os, long* oc, long* ns,
                       long* nc)
{
    // "@@ -os[,oc] +ns[,nc] @@..."
    if (line.compare(0, 3, "@@ ") != 0)
        return false;
    size_t end = line.find(" @@", 3);
    if (end == std::string::npos)
        return false;
    std::string range = line.substr(3, end - 3);
    size_t sp = range.find(' ');
    if (sp == std::string::npos)
        return false;
    std::string ro = range.substr(0, sp), rn = range.substr(sp + 1);
    if (ro.empty() || ro[0] != '-' || rn.empty() || rn[0] != '+')
        return false;
    ro = ro.substr(1);
    rn = rn.substr(1);
    auto parse_one = [](const std::string& r, long* s, long* c) {
        size_t comma = r.find(',');
        if (comma == std::string::npos) {
            *s = strtol(r.c_str(), nullptr, 10);
            *c = 1;
        } else {
            *s = strtol(r.substr(0, comma).c_str(), nullptr, 10);
            *c = strtol(r.substr(comma + 1).c_str(), nullptr, 10);
        }
    };
    parse_one(ro, os, oc);
    parse_one(rn, ns, nc);
    return true;
}

// Tokenize a "diff --git" remainder honoring C-quotes (for fallback paths).
bool parse_git_sides(const std::string& rest, std::string* a, std::string* b)
{
    if (rest.empty())
        return false;
    auto qend = [](const std::string& s, size_t i) -> size_t {
        size_t j = i + 1;
        while (j < s.size()) {
            if (s[j] == '\\') {
                j += 2;
                continue;
            }
            if (s[j] == '"')
                return j;
            ++j;
        }
        return std::string::npos;
    };
    if (rest[0] == '"') {
        size_t q = qend(rest, 0);
        if (q == std::string::npos || q + 1 >= rest.size() || rest[q + 1] != ' ')
            return false;
        *a = unquote_git_path(rest.substr(0, q + 1));
        *b = unquote_git_path(rest.substr(q + 2));
        return true;
    }
    // Unquoted: split on " b/" preferably, else last " a/" or quoted b-side.
    size_t pos = rest.find(" b/");
    if (pos != std::string::npos) {
        *a = unquote_git_path(rest.substr(0, pos));
        *b = unquote_git_path(rest.substr(pos + 1));
        return !a->empty() && !b->empty();
    }
    // Single candidate on " a/" or quote.
    size_t best = std::string::npos;
    for (size_t i = 0; i < rest.size(); ++i) {
        if (rest[i] == ' ' && i + 1 < rest.size() &&
            (rest.compare(i + 1, 2, "a/") == 0 || rest[i + 1] == '"'))
            best = i;
    }
    if (best == std::string::npos)
        return false;
    *a = unquote_git_path(rest.substr(0, best));
    *b = unquote_git_path(rest.substr(best + 1));
    return !a->empty() && !b->empty();
}

// One recognized diff block start: the line index plus the block kind
// (combined, git-style, or plain unified — plain carries no header line,
// so it starts at its own `--- ` label and is the only kind the GNU
// patch -p1 fallback applies to).
struct PatchBlockStart {
    size_t line;
    bool cc;
    bool plain;
};

// The label body of a ---/+++ line: everything after the four-character
// prefix, up to the tab that starts the optional timestamp stamp.
std::string patch_label_body(const std::string& t)
{
    std::string body = t.substr(4);
    size_t tab = body.find('\t');
    if (tab != std::string::npos)
        body = body.substr(0, tab);
    return body;
}

// Find every diff block start in a raw-split patch. Three shapes count:
//
//   - "diff --git a/... b/..." (git-style; projeny's own format);
//   - "diff --cc ..."/"diff --combined ..." (combined merge diffs, kept
//     as their own always-failing blocks so per-file application reports
//     them as a failure with a usable path instead of silently ignoring
//     them, which would diverge from parsers that count every header);
//   - a plain unified diff block: a "--- <label>" line followed by a
//     "+++ <label>" line, the shape traditional diff tools emit without
//     any "diff --git" header. Such a patch usually carries a prose
//     preamble before the first block. A pair starts a plain block when
//     a "@@" hunk header follows it, or when one side is /dev/null (the
//     hunk-less empty-file add or delete GNU diff emits); a pair with
//     neither is prose, not a block.
//
// Lines between blocks (a preamble, mail headers, diffstats) never start
// blocks, and neither do ---/+++ shapes inside a hunk body: hunk bodies
// are tracked against their @@ header's line counts, so a removed
// "-- foo" / added "++ foo" pair inside a hunk can never be mistaken for
// a block start. The first ---/+++ pair after a git-style or combined
// header belongs to that block itself and never starts a plain block.
std::vector<PatchBlockStart> find_patch_block_starts(
    const std::vector<std::string>& lines)
{
    std::vector<PatchBlockStart> out;
    bool in_hunk = false;        // inside a @@ body: counts not exhausted
    long old_rem = 0, new_rem = 0;
    bool labels_pending = false; // a git-style block still owes its labels
    size_t i = 0;
    while (i < lines.size()) {
        std::string t = no_cr(lines[i]);
        if (t.compare(0, 11, "diff --git ") == 0) {
            out.push_back({i, false, false});
            labels_pending = true;
            in_hunk = false;
            ++i;
            continue;
        }
        if (t.compare(0, 10, "diff --cc ") == 0 ||
            t.compare(0, 16, "diff --combined ") == 0) {
            out.push_back({i, true, false});
            labels_pending = true;
            in_hunk = false;
            ++i;
            continue;
        }
        if (in_hunk) {
            char c = t.empty() ? ' ' : t[0];
            if (c == '\\') {
                // "\ No newline at end of file": a marker, not body text.
                ++i;
                continue;
            }
            if (c == ' ') {
                --old_rem;
                --new_rem;
            } else if (c == '-') {
                --old_rem;
            } else if (c == '+') {
                --new_rem;
            } else {
                // Not a hunk line: the body ended early (a malformed
                // hunk). Resume normal scanning on this same line.
                in_hunk = false;
                continue;
            }
            if (old_rem <= 0 && new_rem <= 0)
                in_hunk = false;
            ++i;
            continue;
        }
        long os = 0, oc = 0, ns = 0, nc = 0;
        if (parse_hunk_header(t, &os, &oc, &ns, &nc)) {
            // A "@@" hunk header (reached here only outside a hunk body:
            // in_hunk hands a stray header here via its early-end path).
            // Track the body so its content cannot start blocks, and stop
            // owing labels: a git-style block's own labels always come
            // before its first hunk.
            in_hunk = true;
            old_rem = oc;
            new_rem = nc;
            labels_pending = false;
            ++i;
            continue;
        }
        if (t.compare(0, 4, "--- ") == 0 && i + 1 < lines.size() &&
            no_cr(lines[i + 1]).compare(0, 4, "+++ ") == 0) {
            if (labels_pending) {
                // The git-style block's own labels.
                labels_pending = false;
                i += 2;
                continue;
            }
            long os2 = 0, oc2 = 0, ns2 = 0, nc2 = 0;
            bool hunk_follows =
                i + 2 < lines.size() &&
                parse_hunk_header(no_cr(lines[i + 2]), &os2, &oc2, &ns2,
                                  &nc2);
            bool devnull = patch_label_body(t) == "/dev/null" ||
                           patch_label_body(no_cr(lines[i + 1])) ==
                               "/dev/null";
            if (hunk_follows || devnull) {
                out.push_back({i, false, true});
                i += 2;
                continue;
            }
        }
        ++i;
    }
    return out;
}

// GNU `patch -p1` fallback for plain unified blocks. A label with no
// a/, b/, or workdir prefix is ambiguous: `diff -u old/f new/f` and
// recursive `diff -ruN oldtree newtree` emit the emitter's own directory
// as the first component (`--- oldtree/sub/m.txt`), which -p1 strips,
// while a genuinely tree-relative label (`--- src/a.c`) must stay whole.
// Decide with the tree when one is available: keep the unstripped path
// when it exists in the tree, else strip one component when that path
// exists. A block the tree cannot decide (either form missing — the
// typical case is a `diff -ruN` add, whose target exists nowhere yet)
// follows the patch's first decided block, so the add lands beside the
// patch's modified and deleted files; when NO block can decide, a side
// whose unstripped first component is itself absent from the tree is
// treated as an emitter directory and stripped (the lone `diff -ruN`
// add; a label with a single component cannot be stripped and stays).
// Called from parse_patch when the caller supplies the tree the patch
// targets. Callers without a tree keep raw paths: every projeny-
// generated patch is a/-prefixed, so nothing changes for them.
void resolve_plain_strips(std::vector<PBlock>& blocks,
                          const std::string& treedir)
{
    if (treedir.empty())
        return;
    auto exists = [&treedir](const std::string& rel) {
        return !rel.empty() && path_exists(join_path(treedir, rel));
    };
    // One-component strip of a prefix-free label: false when the label
    // has no second component (a top-level file cannot lose its only
    // name). A suffix of a path with no ".." cannot gain one, and
    // check_patch_member_path already validated the whole label, so the
    // stripped result needs no re-validation.
    auto strip_one = [](const std::string& rel, std::string* out) {
        size_t slash = rel.find('/');
        if (slash == std::string::npos || slash + 1 >= rel.size())
            return false;
        *out = rel.substr(slash + 1);
        return !out->empty() && *out != ".";
    };
    // Which strip a block wants: 0 keep, 1 strip, -1 undecided. Only a
    // strippable side can decide; a block with no strippable side (a/-
    // prefixed, wid-prefixed, or epoch-marked sides) is never touched.
    auto block_verdict = [&](const PBlock& blk) {
        int v = -1;
        auto side = [&](bool strippable, const std::string& rel) {
            if (!strippable || v != -1)
                return;
            std::string r1;
            if (exists(rel))
                v = 0;
            else if (strip_one(rel, &r1) && exists(r1))
                v = 1;
        };
        side(blk.old_strippable, blk.old_rel);
        side(blk.new_strippable, blk.new_rel);
        return v;
    };
    // The whole patch's verdict: the first plain block the tree can
    // decide pins the strip convention for every undecided block.
    int patch_verdict = -1;
    for (const PBlock& blk : blocks) {
        if (!blk.is_plain)
            continue;
        int v = block_verdict(blk);
        if (v != -1) {
            patch_verdict = v;
            break;
        }
    }
    // First-component probe for blocks no verdict covers: strip a side
    // only when the whole label has a second component and its first
    // component (the presumed emitter directory) is itself absent from
    // the tree — a tree-relative label whose leading directory exists
    // (or a top-level single-component label) keeps the raw path.
    auto probe = [&](bool strippable, const std::string& rel) {
        if (!strippable)
            return false;
        size_t slash = rel.find('/');
        if (slash == std::string::npos)
            return false; // single component: nothing to strip
        std::string first = rel.substr(0, slash);
        if (exists(first))
            return false; // plausible tree directory: keep the raw path
        std::string r1;
        return strip_one(rel, &r1);
    };
    for (PBlock& blk : blocks) {
        if (!blk.is_plain)
            continue;
        if (!blk.old_strippable && !blk.new_strippable)
            continue;
        bool strip_old = false, strip_new = false;
        int v = block_verdict(blk);
        if (v == -1 && patch_verdict != -1)
            v = patch_verdict;
        if (v != -1) {
            strip_old = blk.old_strippable && v == 1;
            strip_new = blk.new_strippable && v == 1;
        } else {
            strip_old = probe(blk.old_strippable, blk.old_rel);
            strip_new = probe(blk.new_strippable, blk.new_rel);
        }
        std::string r1;
        if (strip_old && strip_one(blk.old_rel, &r1))
            blk.old_rel = r1;
        if (strip_new && strip_one(blk.new_rel, &r1))
            blk.new_rel = r1;
    }
}

std::vector<PBlock> parse_patch(const std::string& patch, const std::string& wid,
                                const std::string& treedir)
{
    std::vector<PBlock> out;
    if (patch.empty())
        return out;
    if (patch.find('\0') != std::string::npos)
        die("patch contains NUL bytes; refusing (a well-formed patch is text: binary content travels base64-encoded)");
    std::vector<std::string> lines = split_raw(patch);
    // NOTE: no trailing-empty pop here. split_raw never yields a spurious
    // final element (a trailing '\n' produces no extra entry), so a trailing
    // "" is always a real blank line — typically trailing context of the
    // last hunk or a binary literal terminator — and dropping it would
    // corrupt raw roundtrips (the setup/commit filters rejoin blocks
    // byte-exact) and miscount the last hunk.
    std::vector<size_t> starts;
    std::vector<bool> is_cc;
    std::vector<bool> is_plain;
    for (const PatchBlockStart& st : find_patch_block_starts(lines)) {
        starts.push_back(st.line);
        is_cc.push_back(st.cc);
        is_plain.push_back(st.plain);
    }
    for (size_t s = 0; s < starts.size(); ++s) {
        size_t e = (s + 1 < starts.size()) ? starts[s + 1] : lines.size();
        PBlock blk;
        std::string first = no_cr(lines[starts[s]]);
        blk.header_line = first;
        std::string minus_body, plus_body;
        std::string minus_stamp, plus_stamp;
        bool have_minus = false, have_plus = false;
        if (is_cc[s]) {
            blk.is_combined = true;
            // Combined header carries a single path ("diff --cc <path>").
            std::string rest;
            if (first.compare(0, 10, "diff --cc ") == 0)
                rest = first.substr(10);
            else
                rest = first.substr(16);
            rest = unquote_git_path(rest);
            // Strip a/ b/ and wid prefixes the same way as normal sides.
            bool miss = false;
            std::string rel = label_to_rel(rest, wid, &miss);
            if (!miss && !rel.empty()) {
                blk.old_rel = blk.new_rel = rel;
                blk.has_old = blk.has_new = true;
            } else if (!rest.empty() && rest != "/dev/null") {
                // Fall back to the raw token so diagnostics still name it.
                // Still traversal-checked: a combined-diff path must never
                // escape the tree either.
                std::string r = rest;
                if (r.compare(0, 2, "a/") == 0 || r.compare(0, 2, "b/") == 0)
                    r = r.substr(2);
                check_patch_member_path(rest, r);
                blk.old_rel = blk.new_rel = r;
                blk.has_old = blk.has_new = true;
            }
            // Parse hunks below (they will not match; apply fails cleanly).
        } else if (first.compare(0, 11, "diff --git ") == 0) {
            std::string rest = first.size() > 11 ? first.substr(11) : "";
            std::string ga, gb;
            if (parse_git_sides(rest, &ga, &gb)) {
                blk.git_a = ga;
                blk.git_b = gb;
            }
        } else {
            // A plain unified block starts at its own `--- ` label: the
            // header line is the old side (the label scan below begins
            // after it; the +++ side is picked up there). The raw line is
            // split like any other label, so a trailing '\r' rides along
            // as content exactly as it does for git-block labels. The
            // timestamp stamp is kept: GNU diff's epoch stamp is what
            // marks a nonexistent side (see the resolution below).
            std::string body, stamp;
            split_label_stamp_raw(lines[starts[s]].substr(4), &body, &stamp);
            minus_body = body;
            minus_stamp = stamp;
            have_minus = true;
        }
        // Labels and extended headers, in block order: every well-formed
        // emitter (git, GNU diff, projeny) writes them before the first
        // @@ hunk. Once hunk content begins, a body line rendered as
        // "--- x" is a REMOVED line whose text starts with "-- " (and
        // "+++ x" an ADDED "++ x" line), never a label — so the scan
        // stops recognizing ---/+++ (and header lines generally) at the
        // first hunk header. Without that, a hunk that deletes such a
        // line would silently re-target the whole block at the in-hunk
        // text, where GNU patch sees nothing but hunk content.
        bool in_hunk_body = false;
        for (size_t k = starts[s] + 1; k < e; ++k) {
            std::string l = lines[k];
            std::string t = no_cr(l);
            long hos = 0, hoc = 0, hns = 0, hnc = 0;
            if (!in_hunk_body &&
                parse_hunk_header(t, &hos, &hoc, &hns, &hnc))
                in_hunk_body = true; // hunk content follows; no more labels
            if (in_hunk_body)
                continue;
            if (t.compare(0, 9, "old mode ") == 0)
                blk.old_mode = t.substr(9);
            else if (t.compare(0, 9, "new mode ") == 0)
                blk.new_mode = t.substr(9);
            else if (t.compare(0, kFrozenMtimeHeaderLen,
                               kFrozenMtimeHeader) == 0)
                blk.frozen_mtime = parse_frozen_mtime_value(
                    t.substr(kFrozenMtimeHeaderLen));
            else if (t.compare(0, 17, "deleted file mode") == 0) {
                blk.is_deleted = true;
                std::string v = t.size() > 18 ? ltrim(t.substr(17)) : "";
                blk.old_mode = v;
            } else if (t.compare(0, 13, "new file mode") == 0) {
                blk.is_new = true;
                std::string v = t.size() > 14 ? ltrim(t.substr(13)) : "";
                blk.new_mode = v;
            } else if (t.compare(0, 12, "rename from ") == 0) {
                blk.is_rename = true;
                std::string v = t.substr(12);
                if (!v.empty() && v[0] == ' ')
                    v = v.substr(1);
                blk.rename_from = unquote_git_path(v);
            } else if (t.compare(0, 10, "rename to ") == 0) {
                blk.is_rename = true;
                std::string v = t.substr(10);
                if (!v.empty() && v[0] == ' ')
                    v = v.substr(1);
                blk.rename_to = unquote_git_path(v);
            } else if (t.compare(0, 12, "Binary files") == 0 ||

                       t.compare(0, 16, "GIT binary patch") == 0) {
                blk.is_binary = true;
            } else if (t.compare(0, 4, "--- ") == 0) {
                std::string body, stamp;
                split_label_stamp_raw(l.substr(4), &body, &stamp);
                // Body may carry trailing '\r' as content only for weird
                // names; keep verbatim (labels never end with content '\r'
                // except CRLF-named files, which stay consistent).
                minus_body = body;
                minus_stamp = stamp;
                have_minus = true;
            } else if (t.compare(0, 4, "+++ ") == 0) {
                std::string body, stamp;
                split_label_stamp_raw(l.substr(4), &body, &stamp);
                plus_body = body;
                plus_stamp = stamp;
                have_plus = true;
            }
        }
        // Binary payload parsing happens after the ---/+++/rename fallback
        // below (it needs no paths): see the GIT binary patch decode after
        // the hunk loop.
        //
        // Resolve the sides. A /dev/null side is missing, as always. A side
        // stamped with the GNU diff -N epoch timestamp is missing TOO, but
        // that is decided after the hunk loop below (see
        // hunks_say_created/removed): the stamp only marks a nonexistent
        // side for hunks shaped like a creation or a removal, and the
        // hunks are not known yet here.
        if (have_minus) {
            bool miss = false;
            blk.old_rel = label_to_rel(minus_body, wid, &miss);
            blk.has_old = !miss;
            if (miss)
                blk.is_new = true;
        }
        if (have_plus) {
            bool miss = false;
            blk.new_rel = label_to_rel(plus_body, wid, &miss);
            blk.has_new = !miss;
            if (miss)
                blk.is_deleted = true;
        }
        // Normalize rename paths (bare workdir-relative, maybe wid-prefixed).
        // Rename from/to lines carry one path each (git may even emit
        // absolute paths there), so validate exactly like patch labels:
        // absolute or ".."-carrying results are traversal attempts.
        auto norm_rename = [&](const std::string& p) -> std::string {
            std::string u = p;
            if (u.compare(0, 2, "a/") == 0 || u.compare(0, 2, "b/") == 0)
                u = u.substr(2);
            if (!wid.empty()) {
                if (u == wid)
                    u = "";
                else if (u.compare(0, wid.size() + 1, wid + "/") == 0)
                    u = u.substr(wid.size() + 1);
            }
            check_patch_member_path(p, u);
            return u;
        };
        if (blk.is_rename) {
            blk.rename_from = norm_rename(blk.rename_from);
            blk.rename_to = norm_rename(blk.rename_to);
            if (!have_minus) {
                blk.old_rel = blk.rename_from;
                blk.has_old = true;
            }
            if (!have_plus) {
                blk.new_rel = blk.rename_to;
                blk.has_new = true;
            }
        }
        if (!have_minus && !have_plus) {
            // Mode-only / empty-file / pure-rename: fall back to diff --git
            // sides.
            if (!blk.git_a.empty() || !blk.git_b.empty()) {
                bool ma = false, mb = false;
                std::string ra = blk.git_a.empty()
                                     ? ""
                                     : label_to_rel(blk.git_a, wid, &ma);
                std::string rb = blk.git_b.empty()
                                     ? ""
                                     : label_to_rel(blk.git_b, wid, &mb);
                if (blk.git_a == "/dev/null" || blk.git_b == "/dev/null") {
                    blk.has_old = blk.git_a != "/dev/null";
                    blk.has_new = blk.git_b != "/dev/null";
                    blk.old_rel = blk.has_old ? ra : "";
                    blk.new_rel = blk.has_new ? rb : "";
                } else if (!ma && !mb) {
                    blk.has_old = blk.has_new = true;
                    blk.old_rel = ra;
                    blk.new_rel = rb;
                } else {
                    // One side /dev/null without ---/+++: new/deleted empty.
                    blk.has_old = !ma;
                    blk.has_new = !mb;
                    blk.old_rel = ra;
                    blk.new_rel = rb;
                    if (ma)
                        blk.is_new = true;
                    if (mb)
                        blk.is_deleted = true;
                }
            }
        }
        // Parse hunks. A hunk's body is exactly its @@ header's line counts,
        // so once both counts run out the block's remaining
        // ' '/'-'/'+'-starting lines are prose (a trailing mail signature, a
        // diffstat) and must be ignored — GNU patch stops reading the hunk
        // at its counts, and find_patch_block_starts above scans the very
        // same way. Without this, a trailing "-- " signature line became a
        // spurious removed line (a conflict) and a diffstat line literal
        // file content. "\ No newline" markers still attach after
        // exhaustion, and a later "@@" header still starts the next hunk.
        PHunk* cur = nullptr;
        long rem_old = 0, rem_new = 0;
        bool body_done = false;
        for (size_t k = starts[s] + 1; k < e; ++k) {
            std::string l = lines[k];
            std::string t = no_cr(l);
            long os = 0, oc = 0, ns = 0, nc = 0;
            if (t.compare(0, 3, "@@ ") == 0 && parse_hunk_header(t, &os, &oc,
                                                                &ns, &nc)) {
                PHunk h;
                h.old_start = os;
                h.old_count = oc;
                h.new_start = ns;
                h.new_count = nc;
                blk.hunks.push_back(h);
                cur = &blk.hunks.back();
                rem_old = oc;
                rem_new = nc;
                body_done = rem_old <= 0 && rem_new <= 0;
                continue;
            }
            if (!cur)
                continue;
            if (t.empty()) {
                if (!body_done) {
                    cur->lines.push_back({' ', ""}); // blank context
                    --rem_old;
                    --rem_new;
                    if (rem_old <= 0 && rem_new <= 0)
                        body_done = true;
                }
                continue;
            }
            char c = l[0];
            if (c == ' ' || c == '-' || c == '+') {
                if (body_done)
                    continue; // prose past the counted body
                // " " (lone space) is a blank context line.
                std::string text = (l.size() == 1 && c == ' ') ? "" : l.substr(1);
                cur->lines.push_back({c, text});
                if (c == ' ') {
                    --rem_old;
                    --rem_new;
                } else if (c == '-') {
                    --rem_old;
                } else {
                    --rem_new;
                }
                if (rem_old <= 0 && rem_new <= 0)
                    body_done = true;
            } else if (c == '\\') {
                // "\ No newline at end of file": attach to previous line.
                if (!cur->lines.empty()) {
                    char p = cur->lines.back().op;
                    if (p == '-')
                        cur->old_no_nl = true;
                    else if (p == '+')
                        cur->new_no_nl = true;
                    else if (p == ' ') {
                        cur->old_no_nl = true;
                        cur->new_no_nl = true;
                    }
                }
            } else {
                cur = nullptr; // end of hunk body
            }
        }
        for (auto& h : blk.hunks) {
            if (h.old_no_nl)
                blk.old_no_nl_file = true;
            if (h.new_no_nl)
                blk.new_no_nl_file = true;
        }
        // GNU diff -N epoch sides (see stamp_is_epoch): decided here, once
        // the hunks are known. An epoch-stamped side is nonexistent exactly
        // like a /dev/null side — the block becomes a creation (old side)
        // or a removal (plus side) — but only when the hunk shape agrees
        // (hunks_say_created/removed): an epoch mtime on a REAL file makes
        // a plain modify's stamp the epoch too, and GNU patch applies that
        // as a modify, so the stamp alone must not turn the side missing.
        // The label's path is kept in old_rel/new_rel so diagnostics and
        // the side-path queries still name the file. git and projeny
        // patches never carry timestamp stamps, so this only fires on
        // GNU-style input.
        if (have_minus && blk.has_old && stamp_is_epoch(minus_stamp) &&
            hunks_say_created(blk.hunks)) {
            blk.has_old = false;
            blk.is_new = true;
        }
        if (have_plus && blk.has_new && stamp_is_epoch(plus_stamp) &&
            hunks_say_removed(blk.hunks)) {
            blk.has_new = false;
            blk.is_deleted = true;
        }
        if (is_plain[s]) {
            blk.is_plain = true;
            // Only sides that still exist can be stripped: a side the
            // epoch rule turned missing has has_old/has_new false and
            // keeps its raw label path for diagnostics (its target is
            // created or removed whole, so no strip decision is needed
            // to find it — the other side's decision carries the block).
            if (have_minus && blk.has_old)
                blk.old_strippable = plain_side_strippable(minus_body, wid);
            if (have_plus && blk.has_new)
                blk.new_strippable = plain_side_strippable(plus_body, wid);
        }
        // Raw block text (for the setup/commit filters that drop blocks).
        {
            std::string raw;
            for (size_t k = starts[s]; k < e; ++k) {
                raw += lines[k];
                raw += '\n';
            }
            blk.raw = raw;
        }
        // Decode our base64 `GIT binary patch` literals (new first, then
        // old, each terminated by a blank line). Anything else claiming to
        // be binary (a bare `Binary files ... differ` stanza, or a foreign
        // base85/deflate section) keeps is_binary with no payload: it fails
        // cleanly at apply time instead of dying here.
        if (blk.is_binary) {
            size_t g = starts.size(); // line index of "GIT binary patch"
            for (size_t k = starts[s] + 1; k < e; ++k) {
                if (no_cr(lines[k]) == "GIT binary patch") {
                    g = k;
                    break;
                }
            }
            if (g < e) {
                std::vector<std::string> payloads;
                bool ok = true;
                size_t k = g + 1;
                for (int li = 0; li < 2 && ok; ++li) {
                    if (k >= e || no_cr(lines[k]).compare(0, 8, "literal ") != 0) {
                        ok = false;
                        break;
                    }
                    long want = strtol(no_cr(lines[k]).substr(8).c_str(),
                                       nullptr, 10);
                    if (want < 0) {
                        ok = false;
                        break;
                    }
                    ++k;
                    std::string b64;
                    while (k < e && !no_cr(lines[k]).empty() &&
                           no_cr(lines[k]).compare(0, 8, "literal ") != 0 &&
                           no_cr(lines[k]).compare(0, 6, "delta ") != 0) {
                        // Base64 lines carry no '\r' from our encoder, but
                        // tolerate CRLF patches by stripping one trailing CR.
                        b64 += no_cr(lines[k]);
                        ++k;
                    }
                    std::string bytes;
                    if (!base64_decode(b64, &bytes) ||
                        (long)bytes.size() != want) {
                        ok = false;
                        break;
                    }
                    payloads.push_back(bytes);
                    // Consume the blank terminator when present (tolerate a
                    // missing one at the end of the block).
                    if (k < e && no_cr(lines[k]).empty())
                        ++k;
                }
                if (ok && payloads.size() == 2) {
                    blk.bin_new = payloads[0];
                    blk.bin_old = payloads[1];
                    blk.binary_has_payload = true;
                }
            }
        }
        out.push_back(blk);
    }
    // Plain blocks with prefix-free labels may need the GNU patch -p1
    // strip fallback; that needs the tree, so it runs here, after every
    // block is parsed and with the caller's target tree (empty when the
    // caller has none: raw paths stand).
    resolve_plain_strips(out, treedir);
    // A plain block has no rename syntax: GNU diff never emits it, and GNU
    // patch applies a differing-name block to the OLD name ("patching file
    // <old name>"). Collapse the sides so the applier modifies the old path
    // and can never move, create, or write the post-image to the new-side
    // path — writing there would clobber an unrelated file the labels
    // merely name (e.g. `--- a.txt` / `+++ b.txt` over a tree that holds an
    // unrelated b.txt). Runs for every caller, with or without a tree, so
    // the applier, the touched-path queries, and the failure display all
    // see the same collapsed block. Git-style blocks keep the
    // differing-sides rename behavior (projeny's emitter and `git diff -M`
    // rely on it), and explicit `rename from/to` headers keep renaming
    // everywhere. An epoch-stamp or /dev/null side leaves the other side's
    // rel non-empty with has_old/has_new false, so the guards skip
    // add/delete blocks (whose missing side is the whole point).
    for (PBlock& blk : out) {
        if (!blk.is_plain || blk.is_rename)
            continue;
        if (!blk.has_old || !blk.has_new)
            continue;
        if (blk.old_rel.empty() || blk.new_rel.empty() ||
            blk.old_rel == blk.new_rel)
            continue;
        blk.new_rel = blk.old_rel;
    }
    return out;
}

// (from, to) pairs of every rename block in `patch` (wid-label form, wid ==
// `wid`). Used by the pending-aware diff to follow a pending rename source
// backwards through committed renames until it names a base-tree path.
std::vector<std::pair<std::string, std::string>> committed_rename_pairs(
    const std::string& patch, const std::string& wid)
{
    std::vector<std::pair<std::string, std::string>> out;
    if (patch.empty())
        return out;
    // No tree here (the committed patch is projeny-generated and
    // a/-prefixed), so plain labels keep their raw paths.
    for (const PBlock& b : parse_patch(patch, wid, "")) {
        if (b.is_rename && b.has_old && b.has_new && !b.rename_from.empty() &&
            !b.rename_to.empty())
            out.push_back({b.rename_from, b.rename_to});
    }
    return out;
}

// ---- frozen-mtime attribute editing ----
//
// The `frozen-mtime <ts>` extended header lives in the same region of a
// block as the old/new mode lines: immediately after the `diff --git` line,
// before any mode lines. Blocks are edited byte-exactly (hunk bodies and
// binary payloads are never re-encoded), so set/unfreeze only ever touch
// the header line itself.

// Rebuild one raw block with its frozen-mtime header set (set=true, value
// `ts`) or removed (set=false). The header is placed right after the block's
// first line (the `diff --git` line) and replaces any existing one.
std::string block_set_frozen(const std::string& raw, bool set, uint64_t ts)
{
    std::vector<std::string> lines = split_raw(raw);
    std::string out;
    for (size_t i = 0; i < lines.size(); ++i) {
        if (i == 0) {
            out += lines[0];
            out += "\n";
            if (set)
                out += kFrozenMtimeHeader + std::to_string(ts) + "\n";
            continue;
        }
        if (no_cr(lines[i]).compare(0, kFrozenMtimeHeaderLen,
                                    kFrozenMtimeHeader) == 0)
            continue; // an existing header: replaced (or dropped) above
        out += lines[i];
        out += "\n";
    }
    return out;
}

// True when `raw` is a bare `diff --git` header line with nothing else: the
// husk an attribute-only block leaves behind once its frozen-mtime header is
// removed. Such a block describes no change at all, so it is dropped rather
// than kept.
bool block_is_husk(const std::string& raw)
{
    std::vector<std::string> lines = split_raw(raw);
    if (lines.size() != 1)
        return false;
    std::string t = no_cr(lines[0]);
    return starts_with(t, "diff --git ") || starts_with(t, "diff --cc ") ||
           starts_with(t, "diff --combined ");
}

// The text of an attribute-only block: `diff --git a/X b/X` plus the
// frozen-mtime header, with no ---/+++/hunks (the analogue of a mode-only
// block, which carries no hunks either).
std::string frozen_attribute_block(const std::string& wid, const std::string& rel,
                                   uint64_t ts)
{
    std::string a = quote_git_path("a/" + wid + "/" + rel);
    std::string b = quote_git_path("b/" + wid + "/" + rel);
    return "diff --git " + a + " " + b + "\n" + kFrozenMtimeHeader +
           std::to_string(ts) + "\n";
}

} // namespace

std::map<std::string, uint64_t> vcs_frozen_mtimes(const std::string& patch,
                                                  const std::string& wid)
{
    std::map<std::string, uint64_t> out;
    if (patch.empty())
        return out;
    // No tree here: frozen-mtime headers only ride projeny-generated
    // blocks, so plain labels keep their raw paths.
    for (const PBlock& b : parse_patch(patch, wid, "")) {
        if (b.frozen_mtime == 0)
            continue;
        // A frozen attribute belongs to the block's live path: the rename
        // destination when both sides exist, else whichever side is named.
        std::string key = !b.new_rel.empty() ? b.new_rel : b.old_rel;
        if (key.empty())
            continue;
        out[key] = b.frozen_mtime;
    }
    return out;
}

std::string vcs_set_frozen_mtimes(const std::string& patch, const std::string& wid,
                                  const std::map<std::string, uint64_t>& frozen)
{
    if (patch.empty() && frozen.empty())
        return patch;
    // No tree here: the rewrite re-emits raw blocks, so plain labels keep
    // their raw paths (projeny patches are a/-prefixed anyway).
    std::vector<PBlock> blocks = parse_patch(patch, wid, "");
    std::string out;
    std::set<std::string> covered;
    for (const PBlock& b : blocks) {
        std::string key = !b.new_rel.empty() ? b.new_rel : b.old_rel;
        auto it = key.empty() ? frozen.end() : frozen.find(key);
        // A deletion never carries the header: a frozen mtime needs a live
        // file, and the attribute dies with the file (matching emit_block,
        // which skips frozen paths on delete blocks).
        bool keep_header = it != frozen.end() && !b.is_deleted;
        std::string raw = keep_header ? block_set_frozen(b.raw, true, it->second)
                                      : block_set_frozen(b.raw, false, 0);
        if (keep_header)
            covered.insert(key);
        if (block_is_husk(raw))
            continue; // attribute-only block whose freeze was removed
        out += raw;
    }
    // Frozen paths the patch does not mention yet (unchanged tarball files):
    // new attribute-only blocks so the attribute has a home in the patch.
    for (const auto& kv : frozen) {
        if (covered.count(kv.first))
            continue;
        out += frozen_attribute_block(wid, kv.first, kv.second);
    }
    return out;
}

namespace {

// ---- Hunk matching/application with fuzz ----

// Check hunk body lines against file lines at pos with fuzz f (ignores up to
// f leading/trailing context lines; '-' lines always checked).
//
// In reverse mode ("already applied" detection) a match is accepted only when
// each maximal run of deleted lines is anchored. This is NOT a proof that the
// deleted lines are absent: they swap to '+' and are never checked as items,
// so when the anchor lines are themselves blank (blank == blank) the checks
// below can pass vacuously. What reverse mode requires here: the post-image
// item following each run (or, for a run reaching the hunk's end, the item
// preceding it) must lie inside the fuzz-verified window; runs touching a
// hunk edge must be justified by the file boundary (the file must not
// continue with the run's deleted content right after the post-image span,
// nor precede the span with it — and a leading run at any position, or a
// mid-hunk run (items on both sides) whose match slid off the header's
// position, rejects a match whose preceding file line is the run's last
// deleted line: the signature of the file holding deleted content spliced
// directly above the matched post-image span); and — via
// hunks_match_all, for reverse matches that had to slide off the header's
// position — the hunk's exact pre-image must not survive as a proper
// sub-window of the file.
// Blank-adjacent deleted runs whose pre-image spans the whole file (the file
// equals context + deleted lines exactly, e.g. all-blank files) remain
// fundamentally ambiguous locally and keep patch(1)-style behavior, as does
// a foreign hunk whose header parks the expected post-image position exactly
// on the spliced span (locally indistinguishable from the applied state that
// header claims — the same exact-position trust that keeps genuine
// re-applications idempotent); pure-insertion hunks keep fuzz so idempotent
// re-application never duplicates insertions.
//
// Accepted tradeoff: a foreign patch with truncated trailing context that
// ends in a deletion can false-negative here on the Already path (the
// boundary checks reject the fuzz level it needs), leading to a re-apply
// attempt that fails into the conflict/Failed path — preferred over silently
// skipping needed deletions. The mid-hunk preceding-content check has the
// same accepted false-negative on the genuinely applied side: an applied
// file whose reverse match slid (content repetition can move it) and whose
// line immediately above the post-image span coincides with the run's last
// deleted line no longer reads as already applied and fails into the
// conflict path instead of the no-op.
bool hunk_matches_at(const std::vector<std::string>& file, size_t pos,
                     const PHunk& h, int fuzz, bool reverse, long expected)
{
    // Collect checkable (file-side) lines with their file offsets.
    struct Item {
        std::string text;
        long file_off; // offset from pos
    };
    // A maximal run of original '-' lines (the deletions). In reverse mode
    // these lines swap to '+' and are never checked as items.
    struct DeletedRun {
        long follower; // item index of the first item after the run, or -1
                       // when the run reaches the hunk's end
        long leader;   // item index of the last item before the run, or -1
                       // when the run starts the hunk (or is the whole hunk)
        bool leading;  // no item before the run (the hunk starts with it)
        std::string first; // first deleted line of the run
        std::string last;  // last deleted line of the run
    };
    std::vector<Item> items;
    std::vector<DeletedRun> runs;
    bool run_open = false;
    long off = 0;
    for (size_t li = 0; li < h.lines.size(); ++li) {
        char op = h.lines[li].op;
        if (reverse && (op == '-' || op == '+'))
            op = (op == '-') ? '+' : '-';
        if (op == ' ' || op == '-') {
            if (run_open) {
                // A maximal deleted run ends right before this line, which
                // is the first item following it: its item index is the
                // size of `items` before it is pushed.
                runs.back().follower = (long)items.size();
                run_open = false;
            }
            items.push_back({h.lines[li].text, off});
            ++off;
        } else if (op == '+') {
            if (reverse) {
                // Swapped to '+': an original '-' line — a deleted line the
                // reverse match never checks as an item. Track its run.
                if (!run_open) {
                    run_open = true;
                    runs.push_back({-1,
                                    items.empty() ? -1 : (long)items.size() - 1,
                                    li == 0, h.lines[li].text,
                                    h.lines[li].text});
                } else {
                    runs.back().last = h.lines[li].text;
                }
            }
            // inserted: no file line consumed
        }
    }
    // (A run still open here reaches the hunk's end and keeps follower -1.)
    // Fuzz skips leading/trailing *context* items (not '-' items).
    size_t lo = 0, hi = items.size();
    // Map items back to hunk lines to know which are context.
    std::vector<char> kinds;
    for (auto& ln : h.lines) {
        char op = ln.op;
        if (reverse && (op == '-' || op == '+'))
            op = (op == '-') ? '+' : '-';
        if (op == ' ' || op == '-')
            kinds.push_back(op);
    }
    int skip_lo = fuzz, skip_hi = fuzz;
    while (lo < hi && skip_lo > 0 && kinds[lo] == ' ') {
        ++lo;
        --skip_lo;
    }
    while (hi > lo && skip_hi > 0 && kinds[hi - 1] == ' ') {
        --hi;
        --skip_hi;
    }
    if (reverse) {
        for (const DeletedRun& r : runs) {
            if (r.follower >= 0 &&
                ((size_t)r.follower < lo || (size_t)r.follower >= hi)) {
                // The follower item is verified at its fixed post-image
                // offset; if the deleted lines were still present it would
                // sit below them. A fuzz level that trims the follower out
                // of the window proves nothing, so reject it (lower fuzz
                // levels keep the follower and get their own chance).
                return false;
            }
            if (r.follower < 0) {
                // Deletion reaching the hunk's end (e.g. an EOF deletion):
                // absence cannot be proven by a follower item. The item
                // before the run must stay inside the window (it anchors
                // the match position — with it trimmed away, fuzz could
                // park the empty-checked span anywhere), and the file must
                // not continue with the deleted content right after the
                // post-image span — an unapplied file always does.
                if (r.leader >= 0 &&
                    ((size_t)r.leader < lo || (size_t)r.leader >= hi))
                    return false;
                size_t after = pos + items.size();
                if (after < file.size() && file[after] == r.first)
                    return false;
            }
            if (r.leading || (r.leader >= 0 && r.follower >= 0)) {
                // Deletion at the very start of the hunk, or mid-hunk (items
                // on both sides of the run): when the reverse match has slid
                // below deleted content, the file line immediately above the
                // matched post-image span is the run's last deleted line —
                // the file holds the deleted run spliced directly above the
                // post-image span (unapplied), so the honest outcome is the
                // forward-apply/conflict path, not a silent skip. At pos == 0
                // nothing can precede the span at all, so the check cannot
                // fire. Leading runs check every non-zero position (a
                // spliced file always slides a leading run's match — the run
                // occupies the top of the pre-image, so the post-image span
                // lands below the header's position). Mid-hunk runs check
                // only slid matches: their deleted lines sit INSIDE the
                // pre-image span, below its leading context, so the line
                // above a match at the header's own position is ordinary
                // file content — rejecting there would break idempotency for
                // every applied hunk whose preceding line repeats the
                // deleted text (e.g. the t79 aaa/bbb alternation, where the
                // pre-image survives elsewhere and forward application would
                // mis-land and corrupt the file). Runs reaching the hunk's
                // end are excluded entirely: their EOF-aligned matches
                // legitimately sit under identical content (an all-blank
                // applied file), and the trailing-run branch above handles
                // them.
                if (pos != 0 && (r.leading || (long)pos != expected) &&
                    file[pos - 1] == r.last)
                    return false;
            }
        }
    }
    for (size_t i = lo; i < hi; ++i) {
        size_t fp = pos + (size_t)items[i].file_off;
        if (fp >= file.size())
            return false;
        if (file[fp] != items[i].text)
            return false;
    }
    return true;
}

// Body counts (header counts ignored for tolerance).
void hunk_body_counts(const PHunk& h, long* rem, long* add, bool reverse)
{
    long r = 0, a = 0;
    for (auto& ln : h.lines) {
        char op = ln.op;
        if (reverse && (op == '-' || op == '+'))
            op = (op == '-') ? '+' : '-';
        if (op == '-')
            ++r;
        else if (op == '+')
            ++a;
    }
    *rem = r;
    *add = a;
}

long hunk_expected(const PHunk& h, bool reverse)
{
    // 0-based expected file index for the hunk start (before offset).
    if (!reverse)
        return h.old_count == 0 ? h.old_start : h.old_start - 1;
    return h.new_count == 0 ? h.new_start : h.new_start - 1;
}

// Find best position for hunk: minimal fuzz, then minimal |pos-expected|,
// ties prefer earlier. Searches the whole file. Returns -1 if none.
long find_hunk_pos(const std::vector<std::string>& file, const PHunk& h,
                   long expected, bool reverse)
{
    for (int f = 0; f <= 2; ++f) {
        long best = -1;
        long best_dist = -1;
        // Clamp expected into range.
        long lo = 0, hi = (long)file.size();
        for (long p = lo; p <= hi; ++p) {
            if (!hunk_matches_at(file, (size_t)p, h, f, reverse, expected))
                continue;
            long dist = p >= expected ? p - expected : expected - p;
            if (best < 0 || dist < best_dist ||
                (dist == best_dist && p < best)) {
                best = p;
                best_dist = dist;
            }
            if (dist == 0)
                break; // cannot beat exact
        }
        if (best >= 0)
            return best;
    }
    return -1;
}

bool hunks_match_all(const std::vector<std::string>& file,
                     const std::vector<PHunk>& hunks, bool reverse)
{
    // Per hunk: whether the reverse match landed exactly where the header
    // says (pos == expected) or had to slide. A slid match is how the
    // blank-adjacent degeneracies manifest (the post-image span parks
    // somewhere the deleted lines used to be); an exact-position match is
    // the normal already-applied state and is trusted as-is.
    std::vector<bool> slid;
    long offset = 0;
    for (auto& h : hunks) {
        long exp = hunk_expected(h, reverse) + offset;
        if (exp < 0)
            exp = 0;
        if (exp > (long)file.size())
            exp = (long)file.size();
        long pos = find_hunk_pos(file, h, exp, reverse);
        if (pos < 0)
            return false;
        slid.push_back(pos != exp);
        long rem = 0, add = 0;
        hunk_body_counts(h, &rem, &add, reverse);
        offset += (reverse ? (rem - add) : (add - rem));
    }
    if (reverse) {
        // Pre-image veto, after every hunk has reverse-matched: a hunk that
        // actually changes content (its pre-image — context + deleted lines,
        // in order — differs from its post-image — context + added lines)
        // must not leave its exact pre-image sitting in the file. If the
        // file still contains that exact line sequence at contiguous
        // offsets, applying the hunk WOULD change the file, so "already
        // applied" is wrong; veto the match and let forward application
        // proceed (patch(1) semantics: it would apply at that spot). The
        // scan is O(file * pre_len) per hunk, fine for the Already path.
        //
        // The veto runs only for hunks whose reverse match SLID (pos !=
        // expected). Narrowing it that way keeps idempotency for hunks
        // whose pre-image is content that recurs throughout the file (an
        // aaa/bbb alternation, a repeated boilerplate line): their applied
        // state reverse-matches exactly where the header says, and scanning
        // there would veto every re-application. Every blank-adjacent
        // degenerate skip reverses at a SLID position (the span parks
        // EOF-aligned or past the deleted blanks), so the narrowing costs
        // nothing where it matters.
        //
        // One exemption preserves idempotency for the genuinely ambiguous
        // degenerate case: when the file EQUALS the hunk's pre-image exactly
        // (p == 0 && pre_len == file.size()), no local algorithm can tell
        // the unapplied state from an applied file that happens to equal its
        // own pre-image (e.g. an all-blank file: pristine [b x7] -> applied
        // [b x5] with hunk pre-image [b x5] — after application the file
        // still equals the pre-image). Such whole-file-pre-image shapes stay
        // patch(1)-style heuristics and may still read as "already applied"
        // on a pristine tree; every other placement of a surviving pre-image
        // is a proper sub-window and vetoes. Pure-insertion hunks never get
        // here (their pre- and post-images are both just the context), so
        // idempotent re-application of fuzz-applied insertions keeps working.
        for (size_t hi = 0; hi < hunks.size(); ++hi) {
            if (!slid[hi])
                continue; // exact-position reverse match: trusted
            const PHunk& h = hunks[hi];
            std::vector<std::string> pre, post;
            for (auto& ln : h.lines) {
                if (ln.op == ' ') {
                    pre.push_back(ln.text);
                    post.push_back(ln.text);
                } else if (ln.op == '-') {
                    pre.push_back(ln.text);
                } else if (ln.op == '+') {
                    post.push_back(ln.text);
                }
            }
            // No '-' lines (pure insertion) or an identity hunk: applying
            // changes nothing the veto could be right about.
            if (pre == post)
                continue;
            size_t n = file.size(), plen = pre.size();
            if (plen == 0 || plen > n)
                continue; // the pre-image cannot appear in this file at all
            for (size_t p = 0; p + plen <= n; ++p) {
                size_t i = 0;
                while (i < plen && file[p + i] == pre[i])
                    ++i;
                if (i < plen)
                    continue;
                if (p == 0 && plen == n)
                    continue; // degenerate whole-file span: exempt (see above)
                return false; // pre-image survives as a proper sub-window
            }
        }
    }
    return true;
}

// Apply hunks to file lines. Returns false if any hunk fails to match.
// Sets ends_nl per new-file markers / preservation rules.
bool apply_hunks(const FileLines& file, const std::vector<PHunk>& hunks,
                 FileLines* result, bool new_no_nl_file)
{
    std::vector<std::string> cur = file.lines;
    long offset = 0;
    bool last_touches_eof = false;
    for (size_t hi = 0; hi < hunks.size(); ++hi) {
        const PHunk& h = hunks[hi];
        long exp = hunk_expected(h, false) + offset;
        if (exp < 0)
            exp = 0;
        if (exp > (long)cur.size())
            exp = (long)cur.size();
        long pos = find_hunk_pos(cur, h, exp, false);
        if (pos < 0)
            return false;
        std::vector<std::string> next;
        next.reserve(cur.size() + 8);
        for (long i = 0; i < pos; ++i)
            next.push_back(cur[(size_t)i]);
        long fp = pos;
        for (auto& ln : h.lines) {
            if (ln.op == ' ') {
                if (fp < (long)cur.size())
                    next.push_back(cur[(size_t)fp]);
                else
                    next.push_back(ln.text);
                ++fp;
            } else if (ln.op == '-') {
                ++fp; // drop
            } else if (ln.op == '+') {
                next.push_back(ln.text);
            }
        }
        for (size_t i = (size_t)fp; i < cur.size(); ++i)
            next.push_back(cur[i]);
        long rem = 0, add = 0;
        hunk_body_counts(h, &rem, &add, false);
        offset += (add - rem);
        cur.swap(next);
        if (hi + 1 == hunks.size()) {
            // Last hunk: does it touch new EOF?
            long new_end = pos;
            for (auto& ln : h.lines) {
                if (ln.op == ' ' || ln.op == '+')
                    ++new_end;
            }
            last_touches_eof = (new_end == (long)cur.size());
        }
    }
    result->lines = cur;
    if (hunks.empty()) {
        result->ends_nl = file.ends_nl;
    } else if (last_touches_eof) {
        result->ends_nl = !hunks.back().new_no_nl;
    } else {
        // If some hunk carried a new marker but did not touch EOF (should
        // not happen in well-formed diffs), honor it conservatively.
        result->ends_nl = new_no_nl_file ? false : file.ends_nl;
    }
    return true;
}

} // namespace

namespace {

enum class BlkStatus { Applied, Already, Failed };

bool is_exec_mode(const std::string& m)
{
    return m == "100755";
}

// The tree-relative spelling of an on-disk member path. `full` is always
// join_path(root, rel) with a validated rel at every call site, so a missing
// prefix means a caller bookkeeping bug: die loudly rather than resolve
// against a bogus base.
std::string rel_under(const std::string& root, const std::string& full)
{
    if (full == root)
        return "";
    if (starts_with(full, root + "/"))
        return full.substr(root.size() + 1);
    die("internal error: '" + full + "' is not inside '" + root + "'");
}

void check_patch_link_target(const std::string& root, const std::string& member,
                             const std::string& target)
{
    // Same validation as tar unpack (tree.cc check_tar_link_target): reject
    // absolute targets and targets that resolve outside the tree so a
    // malicious patch cannot create symlinks escaping the workdir. In-tree
    // ".." spellings (e.g. "sub/link -> ../file") resolve back inside the
    // tree and are fine. `member` is an on-disk path under `root`; the link
    // is named (and its target resolved) tree-relatively.
    if (target.empty())
        return;
    std::string rel = rel_under(root, member);
    if (target[0] == '/')
        die("patch creates symlink '" + rel + "' with absolute target '" +
            target + "'; refusing (symlink escape)");
    std::string resolved;
    if (resolve_link_target(dirname_of(rel), target, &resolved) ==
        LinkResolve::Escapes)
        die("patch creates symlink '" + rel + "' with target '" + target +
            "' (resolves to '" + resolved +
            "'); refusing (link target escapes the tree)");
}

// Binary-safe content probe: lstat first so symlinks compare by target
// string and regular files by raw bytes (NULs included). Directories and
// special files report Other (callers fail those cleanly); missing paths
// report Missing. Never dies on binary bytes.
enum class RawKind { Missing, Link, Regular, Other };

struct RawContent {
    RawKind kind = RawKind::Missing;
    std::string bytes; // link target for links, raw bytes for regular files
};

RawContent read_raw_content(const std::string& full)
{
    RawContent rc;
    struct stat st;
    if (lstat(full.c_str(), &st) != 0)
        return rc;
    if (S_ISLNK(st.st_mode)) {
        rc.kind = RawKind::Link;
        rc.bytes = read_link_target(full);
        return rc;
    }
    if (S_ISREG(st.st_mode)) {
        rc.kind = RawKind::Regular;
        rc.bytes = read_file_bytes(full);
        return rc;
    }
    rc.kind = RawKind::Other;
    return rc;
}

// Write raw bytes as a regular file (binary-safe) or a symlink when
// mode == "120000" (target = bytes, validated like every other link the
// patch creates). Regular writes set an explicit 0755/0644 when mode names
// one, else leave the fresh 0666&~umask bits for the caller to restore.
void write_raw_target(const std::string& root, const std::string& full,
                      const std::string& bytes,
                      const std::string& mode /* "" if keep */)
{
    if (mode == "120000") {
        check_patch_link_target(root, full, bytes);
        make_dirs(dirname_of(full));
        unlink(full.c_str());
        if (symlink(bytes.c_str(), full.c_str()) != 0)
            die("cannot create symlink '" + full + "': " + strerror(errno));
        return;
    }
    make_dirs(dirname_of(full));
    write_file_bytes(full, bytes);
    if (!mode.empty()) {
        mode_t m = is_exec_mode(mode) ? 0755 : 0644;
        if (chmod(full.c_str(), m) != 0)
            die("cannot set permissions on '" + full + "': " + strerror(errno));
    }
}

// True when `full` exists as a NUL-bearing regular file. Text patch paths
// probe this before read_target_lines (which dies on binary bytes): a text
// block meeting a binary file is a content mismatch, reported as a clean
// per-file failure (merge conflict) rather than a hard error. Symlinks,
// missing paths, and non-regular files are never "binary" here.
bool path_is_binary_file(const std::string& full)
{
    struct stat lst;
    if (lstat(full.c_str(), &lst) != 0 || !S_ISREG(lst.st_mode))
        return false;
    int fd = open(full.c_str(), O_RDONLY);
    if (fd < 0)
        return false;
    char buf[65536];
    bool found = false;
    for (;;) {
        ssize_t r = read(fd, buf, sizeof(buf));
        if (r < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (r == 0)
            break;
        if (memchr(buf, 0, (size_t)r) != nullptr) {
            found = true;
            break;
        }
    }
    close(fd);
    return found;
}

void write_target(const std::string& root, const std::string& full,
                  const FileLines& fl,
                  const std::string& mode /* "" if keep */)
{
    if (mode == "120000") {
        // Symlink: content is the single target line. Validate exactly like
        // tar unpack so patch symlinks cannot escape the tree.
        std::string target = fl.lines.empty() ? "" : fl.lines[0];
        check_patch_link_target(root, full, target);
        make_dirs(dirname_of(full));
        unlink(full.c_str());
        if (symlink(target.c_str(), full.c_str()) != 0)
            die("cannot create symlink '" + full + "': " + strerror(errno));
        return;
    }
    make_dirs(dirname_of(full));
    write_file_bytes(full, join_content(fl.lines, fl.ends_nl));
    if (!mode.empty()) {
        mode_t m = is_exec_mode(mode) ? 0755 : 0644;
        if (chmod(full.c_str(), m) != 0)
            die("cannot set permissions on '" + full + "': " + strerror(errno));
    }
}

FileLines read_target_lines(const std::string& full, bool* is_link,
                            std::string* link_target)
{
    struct stat st;
    if (lstat(full.c_str(), &st) != 0) {
        *is_link = false;
        return FileLines();
    }
    if (S_ISLNK(st.st_mode)) {
        *is_link = true;
        std::string target = read_link_target(full);
        if (link_target)
            *link_target = target;
        FileLines fl;
        fl.lines.push_back(target);
        fl.ends_nl = false;
        return fl;
    }
    *is_link = false;
    std::string data = read_file_bytes(full);
    if (data.find('\0') != std::string::npos)
        die("file '" + full + "' is binary; binary files are not supported");
    return split_content(data);
}

// Expected new content of a new-file block (hunks applied to empty).
FileLines new_file_content(const PBlock& blk)
{
    FileLines empty;
    empty.lines.clear();
    empty.ends_nl = true;
    FileLines res;
    if (blk.hunks.empty())
        return empty;
    if (!apply_hunks(empty, blk.hunks, &res, blk.new_no_nl_file))
        res = empty; // unapplyable here; caller treats as failure later
    return res;
}

// Enforce explicit mode on an already-applied file (no-op when the patch
// carries no mode change or targets a symlink).
void enforce_already_mode(const std::string& path, const PBlock& blk)
{
    if (blk.new_mode.empty() || blk.new_mode == "120000")
        return;
    mode_t m = is_exec_mode(blk.new_mode) ? 0755 : 0644;
    if (chmod(path.c_str(), m) != 0)
        die("cannot set permissions on '" + path + "': " + strerror(errno));
}

// Does the patch's last hunk touch new EOF (header heuristic)? Used to decide
// whether trailing-newline enforcement applies. new_no_nl markers only ever
// appear on EOF-touching hunks, so a patch declaring missing newline always
// touches EOF regardless of shifted hunk offsets.
bool touches_new_eof(const FileLines& cur, const PBlock& blk)
{
    if (blk.hunks.empty())
        return false;
    if (blk.new_no_nl_file)
        return true;
    if (cur.lines.empty())
        return true;
    const PHunk& h = blk.hunks.back();
    long n = (long)cur.lines.size();
    long new_end = h.new_start + h.new_count - 1;
    // Tolerance for shifted hunk offsets (fuzz): within a few lines of EOF
    // still counts as touching.
    return new_end >= n - 3;
}

// Enforce trailing-newline state on an already-applied file when the patch
// touches EOF. Rewrites the file with corrected ends_nl, preserving mode.
void enforce_already_newline(const std::string& path, FileLines& cur,
                             const PBlock& blk, bool is_link)
{
    if (is_link || blk.hunks.empty() || cur.lines.empty())
        return;
    if (!touches_new_eof(cur, blk))
        return;
    bool expected = !blk.hunks.back().new_no_nl;
    // File-level flag agrees with the last hunk for well-formed patches;
    // prefer it when it declares missing newline (shifted-offset safety).
    if (blk.new_no_nl_file)
        expected = false;
    if (cur.ends_nl == expected)
        return;
    // Remember the full mode so the rename-based rewrite neither drops
    // +x nor widens restrictive modes (0700->0755) nor leaks rw (0640->0644).
    // An explicit patch mode still wins below; otherwise the exact bits stay.
    mode_t prev_mode = 0;
    bool have_prev_mode = false;
    struct stat sst;
    if (stat(path.c_str(), &sst) == 0 && S_ISREG(sst.st_mode)) {
        prev_mode = (mode_t)(sst.st_mode & 07777);
        have_prev_mode = true;
    }
    cur.ends_nl = expected;
    write_file_bytes(path, join_content(cur.lines, cur.ends_nl));
    if (!blk.new_mode.empty() && blk.new_mode != "120000") {
        mode_t m = is_exec_mode(blk.new_mode) ? 0755 : 0644;
        if (chmod(path.c_str(), m) != 0)
            die("cannot set permissions on '" + path + "': " + strerror(errno));
    } else if (have_prev_mode) {
        struct stat dst_st;
        if (lstat(path.c_str(), &dst_st) == 0 && S_ISREG(dst_st.st_mode) &&
            (mode_t)(dst_st.st_mode & 07777) != prev_mode) {
            if (chmod(path.c_str(), prev_mode) != 0)
                die("cannot set permissions on '" + path + "': " +
                    strerror(errno));
        }
    }
}

void ensure_already_state(const std::string& path, FileLines& cur,
                          const PBlock& blk, bool is_link)
{
    enforce_already_newline(path, cur, blk, is_link);
    enforce_already_mode(path, blk);
}

// Classify a path for patch application. Only symlinks and regular files
// carry readable file content. Directories, FIFOs, sockets and device nodes
// must report per-file failure (so merges conflict) rather than dying in
// read_file_bytes (EISDIR) or hanging forever (opening a FIFO blocks).
enum class PathKind { Missing, Link, Regular, Other };

PathKind path_kind(const std::string& full)
{
    struct stat st;
    if (lstat(full.c_str(), &st) != 0)
        return PathKind::Missing;
    if (S_ISLNK(st.st_mode))
        return PathKind::Link;
    if (S_ISREG(st.st_mode))
        return PathKind::Regular;
    return PathKind::Other;
}

// True when no existing ancestor of `full` strictly below `treedir` is
// anything but a real directory: an lstat (never stat, so nothing is
// followed) walk from the parent chain up to `treedir`. A planted symlink
// ancestor (e.g. "link -> /tmp" inside the target tree with a patch
// touching "link/evil") fails this check, as does a file/special node in
// an ancestor slot. Callers touching treedir/<rel> for reads, unlinks,
// moves, chmods, or conflict-marker writes must check this first and
// report per-file failure/conflict on false instead of following the link
// outside the tree. Missing ancestors are fine (they will be created).
bool ancestors_are_dirs(const std::string& treedir, const std::string& full)
{
    std::string d = dirname_of(full);
    while (d.size() > treedir.size() && starts_with(d, treedir + "/")) {
        struct stat st;
        if (lstat(d.c_str(), &st) == 0 && !S_ISDIR(st.st_mode))
            return false;
        d = dirname_of(d);
    }
    return true;
}

// True when every existing ancestor of `full` (strictly below `treedir`) is
// a directory, so creating `full` cannot fail with ENOTDIR inside make_dirs
// (which would die instead of reporting per-file failure). Also confines
// `full` to `treedir` lexically: even if a ".." rel ever slipped past the
// parse-time check_patch_member_path, the normalized target outside the
// tree is refused here (callers turn it into a per-file failure/conflict,
// never an escape).
//
// Note the lstat (not stat): a symlink ancestor is NOT a directory, so it
// is rejected. This matters because make_dirs() and write_file_bytes()
// both follow symlinks: with an attacker- or user-planted "link -> /tmp"
// inside the target tree, creating "treedir/link/evil" without this check
// would plant "evil" in /tmp. Every creation path under a patch-controlled
// rel must pass through here (directly or via confined_for_write below)
// and fail as a per-file conflict instead of following the link.
//
// Reads, unlinks, moves, and chmods need the same protection even though
// they do not create anything (lstat/read/unlink/chmod all follow
// through-link ancestors): they gate on ancestors_are_dirs above (same
// walk) before touching anything.
bool creatable_under(const std::string& treedir, const std::string& full)
{
    std::string nfull = normalize_lexical(full);
    std::string ntree = normalize_lexical(treedir);
    if (nfull != ntree && !starts_with(nfull, ntree + "/"))
        return false;
    return ancestors_are_dirs(treedir, full);
}

// True when `full` may be (over)written as a regular file under `treedir`:
// confined under `treedir` with no symlink ancestors (see
// creatable_under), and not itself a symlink (a regular write would
// follow it to wherever it points). Conflict-marker writers use this:
// they run after a block already failed, on user-controlled trees (e.g.
// `projeny patch <dir>`), where a planted "link -> /tmp" plus a failing
// block for "link/evil" would otherwise escape the tree through
// make_dirs()/write_file_bytes(), which both follow symlinks. A false
// return means "leave the file for the user"; the conflict itself is
// already recorded by the caller.
bool confined_for_write(const std::string& treedir, const std::string& full)
{
    if (!creatable_under(treedir, full))
        return false;
    struct stat st;
    if (lstat(full.c_str(), &st) == 0 && S_ISLNK(st.st_mode))
        return false;
    return true;
}

BlkStatus apply_block(const std::string& treedir, const PBlock& blk,
                      const std::string& wid, VcsApplyMode mode)
{
    // Resolve target paths.
    std::string old_full, new_full;
    bool have_old_path = false, have_new_path = false;
    if (blk.is_rename) {
        if (blk.rename_from.empty() || blk.rename_to.empty())
            return BlkStatus::Failed;
        old_full = join_path(treedir, blk.rename_from);
        new_full = join_path(treedir, blk.rename_to);
        have_old_path = have_new_path = true;
    } else if (blk.has_old && blk.has_new) {
        if (blk.old_rel == blk.new_rel) {
            old_full = new_full = join_path(treedir, blk.old_rel);
            have_old_path = have_new_path = true;
        } else if (!blk.old_rel.empty() && !blk.new_rel.empty()) {
            // Git-style non-rename with differing sides: treat as rename.
            // Plain blocks never get here — parse_patch collapses their
            // sides to the old name (GNU diff has no rename syntax, and
            // GNU patch applies a differing-name plain block to the old
            // name), so only a diff --git header can bring two differing
            // non-empty sides into this branch.
            old_full = join_path(treedir, blk.old_rel);
            new_full = join_path(treedir, blk.new_rel);
            have_old_path = have_new_path = true;
        } else {
            return BlkStatus::Failed;
        }
    } else if (blk.has_old && !blk.has_new) {
        old_full = join_path(treedir, blk.old_rel);
        have_old_path = true;
    } else if (!blk.has_old && blk.has_new) {
        new_full = join_path(treedir, blk.new_rel);
        have_new_path = true;
    } else {
        // No ---/+++: mode-only or empty-file block; path from diff sides.
        // The wid is stripped here with the block's own wid (parse stores
        // raw sides; the caller threads it through).
        std::string rel;
        if (!blk.git_a.empty() && blk.git_a != "/dev/null") {
            bool miss = false;
            rel = label_to_rel(blk.git_a, wid, &miss);
            if (miss)
                return BlkStatus::Failed;
        }
        if (rel.empty())
            return BlkStatus::Failed;
        old_full = new_full = join_path(treedir, rel);
        have_old_path = have_new_path = true;
    }

    // A binary block carries a `GIT binary patch` payload instead of text
    // hunks, so a rename whose content changed has empty hunks but real
    // bytes to write. Only payload-free renames (pure rename, or mode-only
    // rename of a binary — the emitter omits the payload when the bytes are
    // identical) may take the move-only fast path below; a payload-bearing
    // rename must fall through to the modify path, which verifies the old
    // bytes at the source and writes the new bytes to the destination.
    bool pure_rename = blk.is_rename && blk.hunks.empty() && !blk.is_new &&
                       !blk.is_deleted && !blk.binary_has_payload;
    if (pure_rename) {
        if (blk.is_combined)
            return BlkStatus::Failed;
        // Through-link safety: path_kind/read_target_lines below follow
        // ancestors, and move_path/chmod would mutate through them. A
        // "link -> /tmp" ancestor on either end fails as a conflict
        // without touching anything outside the tree.
        if (!ancestors_are_dirs(treedir, old_full) ||
            !ancestors_are_dirs(treedir, new_full))
            return BlkStatus::Failed;
        PathKind old_k = path_kind(old_full);
        PathKind new_k = path_kind(new_full);
        // Directories/special files at either end are not renameable
        // content: fail cleanly (merge conflicts) instead of dying while
        // reading them.
        if (old_k == PathKind::Other || new_k == PathKind::Other)
            return BlkStatus::Failed;
        bool old_e = old_k != PathKind::Missing;
        bool new_e = new_k != PathKind::Missing;
        if (!old_e && !new_e)
            return BlkStatus::Failed;
        if (!old_e && new_e) {
            // Already renamed: enforce carried mode, then report idempotent.
            // Gate the chmod like any other: through a symlink (ancestor
            // or the file itself) it would touch outside the tree.
            if (!blk.new_mode.empty() && blk.new_mode != "120000") {
                if (!confined_for_write(treedir, new_full))
                    return BlkStatus::Failed;
                mode_t m = is_exec_mode(blk.new_mode) ? 0755 : 0644;
                if (chmod(new_full.c_str(), m) != 0)
                    die("cannot set permissions on '" + new_full +
                        "': " + strerror(errno));
            }
            return BlkStatus::Already; // already renamed
        }
        if (old_e && new_e) {
            // Destination in the way: succeed idempotently only when it
            // holds the same content (same bytes and symlink-ness) as the
            // source; otherwise fail without overwriting. Binary-safe: raw
            // bytes compare (pure renames of binaries carry no payload, so
            // the bytes themselves are the lineage).
            RawContent ro = read_raw_content(old_full);
            RawContent rn = read_raw_content(new_full);
            bool same = ro.kind == rn.kind && ro.kind != RawKind::Other &&
                        ro.kind != RawKind::Missing && ro.bytes == rn.bytes;
            if (same) {
                // Same gate as above: never chmod through a link.
                if (!blk.new_mode.empty() && blk.new_mode != "120000" &&
                    !confined_for_write(treedir, new_full))
                    return BlkStatus::Failed;
                enforce_already_mode(new_full, blk);
                return BlkStatus::Already;
            }
            return BlkStatus::Failed; // destination differs: conflict
        }
        // old_e && !new_e: normal rename. No expected content is stored for
        // pure renames, so lineage is the source's current content itself.
        if (!creatable_under(treedir, new_full))
            return BlkStatus::Failed;
        // The post-move chmod would follow the file itself when the source
        // is a symlink, so refuse that combination before moving (moving
        // first and failing after would leave the tree half-mutated).
        if (!blk.new_mode.empty() && blk.new_mode != "120000" &&
            !confined_for_write(treedir, old_full))
            return BlkStatus::Failed;
        make_dirs(dirname_of(new_full));
        move_path(old_full, new_full);
        // Apply mode change if the rename carries one.
        if (!blk.new_mode.empty() && blk.new_mode != "120000") {
            mode_t m = is_exec_mode(blk.new_mode) ? 0755 : 0644;
            if (chmod(new_full.c_str(), m) != 0)
                die("cannot set permissions on '" + new_full +
                    "': " + strerror(errno));
        }
        return BlkStatus::Applied;
    }

    if (blk.is_combined)
        return BlkStatus::Failed;

    if (blk.is_new) {
        // Through-link safety first (see below).
        if (!ancestors_are_dirs(treedir, new_full))
            return BlkStatus::Failed;
        if (blk.is_binary) {
            // Binary create: the payload's new bytes are the expected
            // content. Without a payload (foreign stanza) there is nothing
            // verifiable to create: fail cleanly (merge conflict).
            if (!blk.binary_has_payload)
                return BlkStatus::Failed;
            PathKind nk = path_kind(new_full);
            if (nk == PathKind::Other)
                return BlkStatus::Failed;
            if (nk != PathKind::Missing) {
                RawContent cur = read_raw_content(new_full);
                bool same_link =
                    (cur.kind == RawKind::Link) == (blk.new_mode == "120000");
                if (same_link && cur.kind != RawKind::Other &&
                    cur.bytes == blk.bin_new) {
                    if (!blk.new_mode.empty() && blk.new_mode != "120000" &&
                        !confined_for_write(treedir, new_full))
                        return BlkStatus::Failed;
                    enforce_already_mode(new_full, blk);
                    return BlkStatus::Already;
                }
                return BlkStatus::Failed;
            }
            if (!creatable_under(treedir, new_full))
                return BlkStatus::Failed;
            write_raw_target(treedir, new_full, blk.bin_new, blk.new_mode);
            return BlkStatus::Applied;
        }
        // Create. Already-applied when the file exists with expected content.
        // Even then, enforce the expected mode so exec-bit drift is repaired.
        // A directory/special file in the way is a clean failure (merge
        // conflicts), never a die (EISDIR) or a hang (FIFO open).
        // Through-link safety first: the existence probe and the content
        // read below follow ancestors, so a "link -> /tmp" ancestor fails
        // here as a conflict without reading anything outside the tree.
        if (!ancestors_are_dirs(treedir, new_full))
            return BlkStatus::Failed;
        PathKind nk = path_kind(new_full);
        if (nk == PathKind::Other)
            return BlkStatus::Failed;
        if (nk != PathKind::Missing) {
            if (!blk.is_binary && path_is_binary_file(new_full))
                return BlkStatus::Failed; // text create vs binary file
            FileLines exp = new_file_content(blk);
            std::string want_mode = blk.new_mode;
            bool is_link = false;
            std::string tgt;
            FileLines cur = read_target_lines(new_full, &is_link, &tgt);
            // Compare bytes (and symlink-ness). Mode differences alone do not
            // count as already-applied; fall through to failure so callers
            // can report precisely... but a mode-only drift with identical
            // content is benign: treat content-equal as already applied
            // (and repair the mode below).
            bool same_link = is_link == (want_mode == "120000");
            if (same_link &&
                join_content(cur.lines, cur.ends_nl) ==
                    join_content(exp.lines, exp.ends_nl)) {
                // Never chmod through a link on the Already path either.
                if (!blk.new_mode.empty() && blk.new_mode != "120000" &&
                    !confined_for_write(treedir, new_full))
                    return BlkStatus::Failed;
                enforce_already_mode(new_full, blk);
                return BlkStatus::Already;
            }
            return BlkStatus::Failed;
        }
        FileLines exp = new_file_content(blk);
        if (!blk.hunks.empty()) {
            FileLines empty;
            if (!apply_hunks(empty, blk.hunks, &exp, blk.new_no_nl_file))
                return BlkStatus::Failed;
        } else {
            exp.lines.clear();
            exp.ends_nl = true;
        }
        if (!creatable_under(treedir, new_full))
            return BlkStatus::Failed;
        write_target(treedir, new_full, exp, blk.new_mode);
        return BlkStatus::Applied;
    }

    if (blk.is_deleted) {
        // Through-link safety: the probe, the content read, and the
        // unlink/remove_recursive below all follow ancestors. A "link ->
        // /tmp" ancestor fails here as a conflict without touching
        // anything outside the tree (unlinking through it would delete
        // outside files). Unlinking the link itself remains allowed: the
        // gate only inspects ancestors, and remove_recursive unlinks a
        // symlink target itself rather than following it.
        if (!ancestors_are_dirs(treedir, old_full))
            return BlkStatus::Failed;
        if (blk.is_binary) {
            // Binary delete: the payload's old bytes must match the file, so
            // deleting a file the user changed becomes a conflict instead of
            // data loss. Without a payload there is nothing to verify
            // against: fail cleanly unless the file is already gone.
            PathKind ok = path_kind(old_full);
            if (ok == PathKind::Missing)
                return BlkStatus::Already;
            if (ok == PathKind::Other)
                return BlkStatus::Failed;
            if (!blk.binary_has_payload)
                return BlkStatus::Failed;
            RawContent cur = read_raw_content(old_full);
            bool same_link =
                (cur.kind == RawKind::Link) == (blk.old_mode == "120000");
            if (!same_link || cur.kind == RawKind::Other ||
                cur.bytes != blk.bin_old)
                return BlkStatus::Failed;
            if (!remove_recursive(old_full))
                return BlkStatus::Failed;
            return BlkStatus::Applied;
        }
        PathKind ok = path_kind(old_full);
        if (ok == PathKind::Missing)
            return BlkStatus::Already;
        if (ok == PathKind::Other)
            return BlkStatus::Failed; // dir/special in the way: conflict
        if (!blk.is_binary && path_is_binary_file(old_full))
            return BlkStatus::Failed; // text delete vs binary file
        bool is_link = false;
        FileLines cur = read_target_lines(old_full, &is_link, nullptr);
        if (blk.hunks.empty()) {
            if (unlink(old_full.c_str()) != 0 && errno != ENOENT)
                return BlkStatus::Failed;
            if (path_exists(old_full))
                return BlkStatus::Failed; // e.g. became a dir: conflict
            return BlkStatus::Applied;
        }
        FileLines dummy;
        if (!apply_hunks(cur, blk.hunks, &dummy, blk.new_no_nl_file)) {
            // Maybe already deleted except leftover? File exists and hunks
            // do not match: fail. (Reverse-delete check: empty file with no
            // hunks handled above.)
            return BlkStatus::Failed;
        }
        if (!remove_recursive(old_full))
            return BlkStatus::Failed;
        return BlkStatus::Applied;
    }

    // Modify (possibly with rename and/or mode change).
    std::string src_full = have_old_path ? old_full : new_full;
    std::string dst_full = have_new_path ? new_full : old_full;
    // Through-link safety for every read/mutation below (path_kind,
    // read_target_lines, move_path, chmod, write_target, and the
    // Already-path enforce helpers all follow ancestors): a "link -> /tmp"
    // ancestor on either end fails as a conflict without touching anything
    // outside the tree.
    if (!ancestors_are_dirs(treedir, src_full) ||
        !ancestors_are_dirs(treedir, dst_full))
        return BlkStatus::Failed;
    if (blk.is_binary) {
        // Binary modify (possibly with rename and/or mode change, possibly a
        // symlink<->file typechange): the payload's old bytes must match the
        // source. Without a payload there is nothing to verify: fail cleanly.
        if (!blk.binary_has_payload)
            return BlkStatus::Failed;
        PathKind src_k = path_kind(src_full);
        if (src_k == PathKind::Other)
            return BlkStatus::Failed;
        if (src_k == PathKind::Missing) {
            // Already applied? The destination holds the new bytes.
            if (path_kind(dst_full) == PathKind::Other)
                return BlkStatus::Failed;
            if (path_exists(dst_full)) {
                RawContent dc = read_raw_content(dst_full);
                bool same_link =
                    (dc.kind == RawKind::Link) == (blk.new_mode == "120000");
                if (same_link && dc.kind != RawKind::Other &&
                    dc.bytes == blk.bin_new) {
                    if (!blk.new_mode.empty() && blk.new_mode != "120000" &&
                        !confined_for_write(treedir, dst_full))
                        return BlkStatus::Failed;
                    enforce_already_mode(dst_full, blk);
                    return BlkStatus::Already;
                }
            }
            return BlkStatus::Failed;
        }
        RawContent sc = read_raw_content(src_full);
        if (sc.kind == RawKind::Other)
            return BlkStatus::Failed;
        bool same_link_old =
            (sc.kind == RawKind::Link) == (blk.old_mode == "120000");
        // Old-side kind is only known when the patch carries mode lines; a
        // bare binary modify (no mode lines) accepts either kind as long as
        // the bytes match.
        bool old_mode_known = !blk.old_mode.empty() || !blk.new_mode.empty();
        if (sc.bytes != blk.bin_old ||
            (old_mode_known && !blk.old_mode.empty() && !same_link_old))
            {
            // Maybe already applied (source already holds the new bytes).
            bool same_link_new =
                (sc.kind == RawKind::Link) == (blk.new_mode == "120000");
            bool new_mode_known = !blk.new_mode.empty();
            if (sc.bytes == blk.bin_new &&
                (!new_mode_known || same_link_new)) {
                std::string dst =
                    blk.is_rename && src_full != dst_full ? dst_full : src_full;
                if (!confined_for_write(treedir, dst) &&
                    (!blk.new_mode.empty() && blk.new_mode != "120000"))
                    return BlkStatus::Failed;
                enforce_already_mode(dst, blk);
                return BlkStatus::Already;
            }
            return BlkStatus::Failed;
        }
        if (path_kind(dst_full) == PathKind::Other)
            return BlkStatus::Failed;
        if (!creatable_under(treedir, dst_full))
            return BlkStatus::Failed;
        std::string eff_mode = blk.new_mode;
        mode_t src_full_mode = 0;
        bool have_src_full_mode = false;
        if (eff_mode.empty()) {
            if (sc.kind == RawKind::Link) {
                eff_mode = "120000";
            } else {
                struct stat sst;
                if (stat(src_full.c_str(), &sst) == 0 &&
                    S_ISREG(sst.st_mode)) {
                    src_full_mode = (mode_t)(sst.st_mode & 07777);
                    have_src_full_mode = true;
                    if (sst.st_mode & 0111)
                        eff_mode = "100755";
                }
            }
        }
        if (eff_mode != "120000") {
            struct stat dst_st;
            if (lstat(dst_full.c_str(), &dst_st) == 0 &&
                S_ISLNK(dst_st.st_mode))
                return BlkStatus::Failed;
        }
        if (blk.is_rename || src_full != dst_full) {
            if (blk.is_rename && src_full != dst_full &&
                path_exists(dst_full)) {
                // Rename onto an existing path: idempotent only when it
                // already holds the new bytes of the expected kind (checked
                // above for src; check dst too when both exist).
                RawContent dc = read_raw_content(dst_full);
                if (dc.kind == RawKind::Other || dc.kind == RawKind::Missing ||
                    ((dc.kind == RawKind::Link) != (eff_mode == "120000")) ||
                    dc.bytes != blk.bin_new)
                    return BlkStatus::Failed;
                remove_recursive(src_full);
            } else {
                write_raw_target(treedir, dst_full, blk.bin_new, eff_mode);
                if (src_full != dst_full)
                    remove_recursive(src_full);
            }
        } else {
            write_raw_target(treedir, dst_full, blk.bin_new, eff_mode);
        }
        if (have_src_full_mode) {
            struct stat dst_st;
            if (lstat(dst_full.c_str(), &dst_st) == 0 &&
                S_ISREG(dst_st.st_mode) &&
                (mode_t)(dst_st.st_mode & 07777) != src_full_mode) {
                if (chmod(dst_full.c_str(), src_full_mode) != 0)
                    die("cannot set permissions on '" + dst_full +
                        "': " + strerror(errno));
            }
        }
        return BlkStatus::Applied;
    }
    PathKind src_k = path_kind(src_full);
    if (src_k == PathKind::Other)
        return BlkStatus::Failed; // dir/special: conflict, not die/hang
    if (src_k == PathKind::Missing) {
        // Already applied? Check the destination: reverse-match hunks there,
        // enforcing mode/newline even on the Already path. Only in
        // kAllowAlready mode: on a freshly extracted tree (kFreshApply) the
        // source cannot legitimately be missing, so this is a conflict, not
        // an already-applied state.
        if (path_kind(dst_full) == PathKind::Other)
            return BlkStatus::Failed;
        // Reverse-match hunks against the destination (whether the block
        // renames or not — both shapes read the same way). A pure rename
        // (empty hunks) whose destination exists is already applied too.
        if (mode == VcsApplyMode::kAllowAlready && path_exists(dst_full)) {
            if (!blk.is_binary && path_is_binary_file(dst_full))
                return BlkStatus::Failed; // text block vs binary file
            bool is_link = false;
            FileLines cur = read_target_lines(dst_full, &is_link, nullptr);
            if ((!blk.hunks.empty() &&
                 hunks_match_all(cur.lines, blk.hunks, true)) ||
                (blk.is_rename && blk.hunks.empty())) {
                if (!confined_for_write(treedir, dst_full))
                    return BlkStatus::Failed;
                ensure_already_state(dst_full, cur, blk, is_link);
                return BlkStatus::Already;
            }
        }
        return BlkStatus::Failed;
    }
    if (blk.hunks.empty()) {
        // Mode-only change (no content hunks): no content read is needed, so
        // binaries (mode-only binary changes carry no payload) apply without
        // ever touching NUL bytes. The chmod below follows the
        // file itself when it is a symlink, so refuse that combination
        // before moving (moving first and failing after would leave the
        // tree half-mutated).
        if (!blk.new_mode.empty() && blk.new_mode != "120000" &&
            !confined_for_write(treedir, src_full))
            return BlkStatus::Failed;
        if (blk.is_rename) {
            if (path_exists(dst_full))
                return BlkStatus::Failed;
            if (!creatable_under(treedir, dst_full))
                return BlkStatus::Failed;
            make_dirs(dirname_of(dst_full));
            move_path(src_full, dst_full);
            src_full = dst_full;
        }
        if (!blk.new_mode.empty() && blk.new_mode != "120000") {
            mode_t m = is_exec_mode(blk.new_mode) ? 0755 : 0644;
            if (chmod(src_full.c_str(), m) != 0)
                die("cannot set permissions on '" + src_full +
                    "': " + strerror(errno));
        }
        return BlkStatus::Applied;
    }
    if (!blk.is_binary && path_is_binary_file(src_full))
        return BlkStatus::Failed; // text modify vs binary file
    bool is_link = false;
    FileLines cur = read_target_lines(src_full, &is_link, nullptr);
    // Already applied? Reverse-match first (like `apply -R --check`),
    // enforcing effective mode and trailing-newline state even when the
    // content already matches so retry/re-setup repairs drift. The reverse
    // match is anchored (hunk_matches_at) plus hunks_match_all's pre-image
    // veto, so a pristine file whose hunk still has its pre-image in place
    // can never read as already applied — but only in kAllowAlready mode.
    // In kFreshApply mode (setup's build_tree_from_patch and rebase's
    // own-base check: the tree was just extracted from the very tarball the
    // patch was diffed against) "already applied" is impossible by
    // construction, so the reverse-match decision is skipped entirely and
    // application proceeds forward: this is what keeps blank-adjacent
    // deletions from being silently dropped on the .projeny critical paths.
    if (mode == VcsApplyMode::kAllowAlready &&
        hunks_match_all(cur.lines, blk.hunks, true)) {
        // For renames the content lives at dst when src is gone; here src
        // exists, so the content is at src. Enforce there.
        // Gate the rewrite/chmod like any other: never write through a link.
        if (!confined_for_write(treedir, src_full))
            return BlkStatus::Failed;
        ensure_already_state(src_full, cur, blk, is_link);
        return BlkStatus::Already;
    }
    FileLines res;
    if (!apply_hunks(cur, blk.hunks, &res, blk.new_no_nl_file))
        return BlkStatus::Failed;
    // A directory/special file at the destination is a clean failure, not a
    // die inside write_target.
    if (path_kind(dst_full) == PathKind::Other)
        return BlkStatus::Failed;
    if (!creatable_under(treedir, dst_full))
        return BlkStatus::Failed;
    // Effective output mode: explicit new mode wins; otherwise a symlink
    // stays a symlink and a regular file keeps its executable bit, so
    // applying a content-only change never silently drops +x.
    std::string eff_mode = blk.new_mode;
    // Full permission snapshot for content-only rewrites (no explicit mode
    // in the patch): write_target is rename-based, so without a restore it
    // would reset restrictive modes (0700->0755 via the inferred 100755, or
    // 0640->0644 via 0666&~umask when non-exec). Restored below; explicit
    // mode changes keep the patch's declared 0755/0644.
    mode_t src_full_mode = 0;
    bool have_src_full_mode = false;
    if (eff_mode.empty()) {
        if (is_link) {
            eff_mode = "120000";
        } else {
            struct stat sst;
            if (stat(src_full.c_str(), &sst) == 0 && S_ISREG(sst.st_mode)) {
                src_full_mode = (mode_t)(sst.st_mode & 07777);
                have_src_full_mode = true;
                if (sst.st_mode & 0111)
                    eff_mode = "100755";
            }
        }
    }
    // A regular write follows the destination itself when it is a symlink:
    // replacing or overwriting through it would touch wherever it points.
    // Symlink outputs (eff_mode 120000) replace the link itself via
    // unlink+symlink and stay allowed; anything else fails as a conflict.
    // (Through-link ancestors were already gated above.)
    if (eff_mode != "120000") {
        struct stat dst_st;
        if (lstat(dst_full.c_str(), &dst_st) == 0 &&
            S_ISLNK(dst_st.st_mode))
            return BlkStatus::Failed;
    }
    if (blk.is_rename) {
        // Write to the new path, remove the old.
        write_target(treedir, dst_full, res, eff_mode);
        if (src_full != dst_full)
            remove_recursive(src_full);
    } else {
        write_target(treedir, dst_full, res, eff_mode);
    }
    if (have_src_full_mode) {
        struct stat dst_st;
        if (lstat(dst_full.c_str(), &dst_st) == 0 &&
            S_ISREG(dst_st.st_mode) &&
            (mode_t)(dst_st.st_mode & 07777) != src_full_mode) {
            if (chmod(dst_full.c_str(), src_full_mode) != 0)
                die("cannot set permissions on '" + dst_full +
                    "': " + strerror(errno));
        }
    }
    return BlkStatus::Applied;
}

VcsFailure failure_for_block(const PBlock& blk, const std::string& wid)
{
    VcsFailure f;
    auto uniq_push = [&](std::vector<std::string>& v, const std::string& p) {
        if (p.empty())
            return;
        if (std::find(v.begin(), v.end(), p) == v.end())
            v.push_back(p);
    };
    if (blk.is_combined) {
        std::string p;
        if (blk.has_old && blk.has_new && blk.old_rel == blk.new_rel)
            p = blk.old_rel;
        else if (!blk.new_rel.empty())
            p = blk.new_rel;
        else if (!blk.old_rel.empty())
            p = blk.old_rel;
        if (!p.empty()) {
            f.display = p;
            f.paths.push_back(p);
        } else if (!blk.header_line.empty()) {
            f.display = blk.header_line;
        } else {
            f.display = "<combined diff>";
        }
        return f;
    }
    if (blk.is_rename) {
        f.display = blk.rename_from + " -> " + blk.rename_to;
        uniq_push(f.paths, blk.rename_from);
        uniq_push(f.paths, blk.rename_to);
        if (f.display.empty() || f.display == " -> ")
            f.display = !blk.header_line.empty() ? blk.header_line : "<rename>";
        return f;
    }
    if (blk.has_old && blk.has_new) {
        if (blk.old_rel == blk.new_rel) {
            f.display = blk.old_rel;
            uniq_push(f.paths, blk.old_rel);
        } else if (!blk.old_rel.empty() && !blk.new_rel.empty()) {
            // Git-style differing sides only: a plain block's sides are
            // collapsed to the old name at parse time, so this arrow can
            // never render for one (it would suggest a move the applier
            // does not make).
            f.display = blk.old_rel + " -> " + blk.new_rel;
            uniq_push(f.paths, blk.old_rel);
            uniq_push(f.paths, blk.new_rel);
        } else if (!blk.old_rel.empty()) {
            f.display = blk.old_rel;
            uniq_push(f.paths, blk.old_rel);
        } else {
            f.display = blk.new_rel;
            uniq_push(f.paths, blk.new_rel);
        }
        if (f.display.empty())
            f.display = !blk.header_line.empty() ? blk.header_line : "<unknown file>";
        return f;
    }
    if (blk.has_old && !blk.has_new) {
        f.display = blk.old_rel.empty() && !blk.header_line.empty() ? blk.header_line
                                                                     : blk.old_rel;
        uniq_push(f.paths, blk.old_rel);
        if (f.display.empty())
            f.display = "<unknown file>";
        return f;
    }
    if (!blk.has_old && blk.has_new) {
        f.display = blk.new_rel.empty() && !blk.header_line.empty() ? blk.header_line
                                                                     : blk.new_rel;
        uniq_push(f.paths, blk.new_rel);
        if (f.display.empty())
            f.display = "<unknown file>";
        return f;
    }
    // No ---/+++: mode-only/empty fallback via diff sides. The wid must be
    // stripped with the block's own wid (callers thread it through); using
    // "" here would leak the wid prefix into merge paths.
    if (!blk.git_a.empty() && blk.git_a != "/dev/null") {
        bool miss = false;
        std::string rel = label_to_rel(blk.git_a, wid, &miss);
        if (!miss && !rel.empty()) {
            f.display = rel;
            f.paths.push_back(rel);
            return f;
        }
        f.display = blk.git_a;
        return f;
    }
    if (!blk.git_b.empty() && blk.git_b != "/dev/null") {
        bool miss = false;
        std::string rel = label_to_rel(blk.git_b, wid, &miss);
        if (!miss && !rel.empty()) {
            f.display = rel;
            f.paths.push_back(rel);
            return f;
        }
        f.display = blk.git_b;
        return f;
    }
    f.display = !blk.header_line.empty() ? blk.header_line : "<unknown file>";
    return f;
}

} // namespace

bool vcs_apply_whole(const std::string& treedir, const std::string& patch,
                     const std::string& wid, VcsApplyMode mode)
{
    if (patch.empty())
        return true;
    if (patch.find('\0') != std::string::npos)
        die("patch contains NUL bytes; refusing (a well-formed patch is text: binary content travels base64-encoded)");
    // Empty modulo whitespace/comments counts as empty.
    bool any = false;
    for (auto& b : parse_patch(patch, wid, treedir)) {
        (void)b;
        any = true;
        break;
    }
    if (!any)
        return true;
    std::vector<PBlock> blocks = parse_patch(patch, wid, treedir);
    for (auto& b : blocks) {
        BlkStatus st = apply_block(treedir, b, wid, mode);
        if (st == BlkStatus::Failed)
            return false;
    }
    return true;
}

std::vector<VcsFailure> vcs_apply_per_file(const std::string& workdir,
                                              const std::string& patch,
                                              const std::string& wid,
                                              VcsApplyMode mode)
{
    std::vector<VcsFailure> failed;
    std::vector<PBlock> blocks = parse_patch(patch, wid, workdir);
    for (size_t i = 0; i < blocks.size(); ++i) {
        BlkStatus st = apply_block(workdir, blocks[i], wid, mode);
        if (st == BlkStatus::Failed)
            failed.push_back(failure_for_block(blocks[i], wid));
    }
    return failed;
}

// Write a conflict-marker file: "<<<<<<< current" + current lines +
// "=======" + patched lines + ">>>>>>> patched", always newline-terminated
// (markers are line-based, so a missing trailing newline is normalized).
// Returns false (writing nothing) when the destination is not confined
// for writing (see confined_for_write): the caller has already recorded
// the conflict, so the file is left for the user instead of following a
// symlink out of the tree.
static bool write_patch_conflict(const std::string& treedir,
                                 const std::string& full,
                                 const std::vector<std::string>& current,
                                 const std::vector<std::string>& patched)
{
    if (!confined_for_write(treedir, full))
        return false;
    std::vector<std::string> out;
    out.push_back("<<<<<<< current");
    for (auto& l : current)
        out.push_back(l);
    out.push_back("=======");
    for (auto& l : patched)
        out.push_back(l);
    out.push_back(">>>>>>> patched");
    make_dirs(dirname_of(full));
    write_file_bytes(full, join_content(out, true));
    return true;
}

// Best-effort desired content for a failed block: hunks applied to empty,
// falling back to the added lines when they do not apply there either.
static std::vector<std::string> desired_from_hunks(const PBlock& blk)
{
    FileLines empty;
    empty.lines.clear();
    empty.ends_nl = true;
    FileLines res;
    if (!blk.hunks.empty() &&
        apply_hunks(empty, blk.hunks, &res, blk.new_no_nl_file))
        return res.lines;
    std::vector<std::string> out;
    for (auto& h : blk.hunks) {
        for (auto& ln : h.lines) {
            if (ln.op == '+')
                out.push_back(ln.text);
        }
    }
    return out;
}

// Turn one failed block into conflict markers inside `treedir`. The block's
// path(s) are already recorded by the caller; this only writes file content:
// modify blocks keep the hunks that match and embed per-hunk markers for the
// ones that do not, new-file blocks pit current bytes against desired bytes,
// deleted-file and rename blocks are left on disk untouched (the user
// resolves them by hand). Every write goes through confined_for_write, so a
// symlink ancestor planted in the target tree (e.g. "link -> /tmp" with a
// failing block for "link/evil" under `projeny patch`) fails as a recorded
// conflict instead of escaping the tree.
static void write_conflict_for_block(const std::string& treedir,
                                     const PBlock& blk)
{
    if (blk.is_combined || blk.is_rename)
        return;
    if (blk.is_binary)
        return; // binary content cannot carry inline markers: the file is
                // left on disk as-is and the conflict is recorded already.
    if (blk.is_new) {
        if (blk.new_rel.empty())
            return;
        std::string full = join_path(treedir, blk.new_rel);
        if (path_is_binary_file(full))
            return; // text conflict vs binary file: leave it
        // Do not even read through a symlink ancestor: the bytes would come
        // from outside the tree (the write below is already gated, but the
        // read must not follow either).
        if (!ancestors_are_dirs(treedir, full))
            return;
        if (path_kind(full) != PathKind::Regular)
            return; // missing (uncomputable), dir/special: leave it
        bool is_link = false;
        FileLines cur = read_target_lines(full, &is_link, nullptr);
        if (is_link)
            return; // symlinks get no inline markers; leave for the user
        write_patch_conflict(treedir, full, cur.lines,
                             desired_from_hunks(blk));
        return;
    }
    if (blk.is_deleted)
        return; // keep the file on disk; the user deletes it by hand
    // Modify. Only single-path content blocks get inline hunk markers;
    // anything rename-shaped is left alone.
    if (!blk.has_old || !blk.has_new || blk.old_rel != blk.new_rel ||
        blk.old_rel.empty() || blk.hunks.empty())
        return;
    std::string full = join_path(treedir, blk.old_rel);
    if (path_is_binary_file(full))
        return; // text conflict vs binary file: leave it
    // Same no-through-link-read rule as above (writes below are gated by
    // confined_for_write already).
    if (!ancestors_are_dirs(treedir, full))
        return;
    PathKind k = path_kind(full);
    if (k == PathKind::Other)
        return; // dir/special in the way: leave it
    if (k == PathKind::Missing) {
        write_patch_conflict(treedir, full, std::vector<std::string>(),
                             desired_from_hunks(blk));
        return;
    }
    bool is_link = false;
    FileLines cur = read_target_lines(full, &is_link, nullptr);
    if (is_link)
        return;
    if (cur.lines.empty() && cur.ends_nl) {
        // Empty file: nothing to match against; pit emptiness vs desired.
        write_patch_conflict(treedir, full, cur.lines,
                             desired_from_hunks(blk));
        return;
    }
    std::vector<std::string> out = cur.lines;
    long offset = 0;
    for (const PHunk& h : blk.hunks) {
        long exp = hunk_expected(h, false) + offset;
        if (exp < 0)
            exp = 0;
        if (exp > (long)out.size())
            exp = (long)out.size();
        long pos = find_hunk_pos(out, h, exp, false);
        if (pos >= 0) {
            // Splice this hunk in (same splice as apply_hunks, one hunk).
            std::vector<std::string> next;
            next.reserve(out.size() + 8);
            for (long i = 0; i < pos; ++i)
                next.push_back(out[(size_t)i]);
            long fp = pos;
            for (auto& ln : h.lines) {
                if (ln.op == ' ') {
                    if (fp < (long)out.size())
                        next.push_back(out[(size_t)fp]);
                    else
                        next.push_back(ln.text);
                    ++fp;
                } else if (ln.op == '-') {
                    ++fp;
                } else if (ln.op == '+') {
                    next.push_back(ln.text);
                }
            }
            for (size_t i = (size_t)fp; i < out.size(); ++i)
                next.push_back(out[i]);
            long rem = 0, add = 0;
            hunk_body_counts(h, &rem, &add, false);
            offset += (add - rem);
            out.swap(next);
            continue;
        }
        // Failed hunk: embed markers at the expected position. The current
        // side is the actual file slice the hunk would have replaced; the
        // patched side is what the hunk wanted (context + additions).
        long rem = 0, add = 0;
        hunk_body_counts(h, &rem, &add, false);
        long old_span = 0;
        for (auto& ln : h.lines) {
            if (ln.op == ' ' || ln.op == '-')
                ++old_span;
        }
        long e = exp;
        if (e > (long)out.size())
            e = (long)out.size();
        long slice_end = e + old_span;
        if (slice_end > (long)out.size())
            slice_end = (long)out.size();
        std::vector<std::string> current_side(out.begin() + (size_t)e,
                                              out.begin() + (size_t)slice_end);
        std::vector<std::string> patched_side;
        for (auto& ln : h.lines) {
            if (ln.op == '+' || ln.op == ' ')
                patched_side.push_back(ln.text);
        }
        std::vector<std::string> marker;
        marker.push_back("<<<<<<< current");
        for (auto& l : current_side)
            marker.push_back(l);
        marker.push_back("=======");
        for (auto& l : patched_side)
            marker.push_back(l);
        marker.push_back(">>>>>>> patched");
        // The marker block replaces the hunk region (no duplication).
        out.erase(out.begin() + (size_t)e,
                  out.begin() + (size_t)slice_end);
        out.insert(out.begin() + (size_t)e, marker.begin(), marker.end());
        offset += (long)marker.size() - (slice_end - e);
    }
    // Confined write (see confined_for_write): a symlink ancestor in the
    // target tree turns this into "leave the file for the user" (the
    // conflict is already recorded) instead of an escape.
    if (!confined_for_write(treedir, full))
        return;
    make_dirs(dirname_of(full));
    write_file_bytes(full, join_content(out, true));
}

bool vcs_apply_with_conflicts(const std::string& treedir,
                              const std::string& patch, const std::string& wid,
                              std::vector<std::string>* conflicts,
                              VcsApplyMode mode)
{
    if (patch.empty())
        return true;
    if (patch.find((char)0) != std::string::npos)
        die("patch contains NUL bytes; refusing (a well-formed patch is text: binary content travels base64-encoded)");
    std::vector<PBlock> blocks = parse_patch(patch, wid, treedir);
    if (blocks.empty())
        return true;
    bool all_clean = true;
    for (size_t i = 0; i < blocks.size(); ++i) {
        const PBlock& blk = blocks[i];
        BlkStatus st = apply_block(treedir, blk, wid, mode);
        if (st != BlkStatus::Failed)
            continue;
        all_clean = false;
        VcsFailure f = failure_for_block(blk, wid);
        for (auto& p : f.paths) {
            if (p.empty())
                continue;
            if (std::find(conflicts->begin(), conflicts->end(), p) ==
                conflicts->end())
                conflicts->push_back(p);
        }
        if (f.paths.empty()) {
            // Opaque block (e.g. combined diff) with no parseable path:
            // still report the display name so the console list is complete.
            std::string d = f.display.empty() ? "<unknown file>" : f.display;
            if (std::find(conflicts->begin(), conflicts->end(), d) ==
                conflicts->end())
                conflicts->push_back(d);
        }
        write_conflict_for_block(treedir, blk);
    }
    return all_clean;
}

// True when `patch` holds at least one diff block by the parser's own
// block-start rules (git-style/combined headers and plain unified
// ---/+++ blocks alike). The `projeny patch`/`apply` "no diff blocks"
// gate uses this instead of its own line scan so the gate can never pass
// text parse_patch would no-op (or refuse text parse_patch would apply).
bool vcs_patch_has_diff_blocks(const std::string& patch)
{
    if (patch.empty())
        return false;
    if (patch.find('\0') != std::string::npos)
        die("patch contains NUL bytes; refusing (a well-formed patch is text: binary content travels base64-encoded)");
    return !find_patch_block_starts(split_raw(patch)).empty();
}

std::vector<std::string> vcs_touched_paths(const std::string& patch,
                                           const std::string& wid,
                                           const std::string& treedir)
{
    std::vector<std::string> out;
    if (patch.empty())
        return out;
    if (patch.find((char)0) != std::string::npos)
        die("patch contains NUL bytes; refusing (a well-formed patch is text: binary content travels base64-encoded)");
    for (auto& b : parse_patch(patch, wid, treedir)) {
        VcsFailure f = failure_for_block(b, wid);
        for (auto& rel : f.paths) {
            if (!rel.empty() &&
                std::find(out.begin(), out.end(), rel) == out.end())
                out.push_back(rel);
        }
        if (f.paths.empty() && !f.display.empty() &&
            std::find(out.begin(), out.end(), f.display) == out.end())
            out.push_back(f.display);
    }
    return out;
}

std::string vcs_drop_deletes_not_in(const std::string& patch,
                                    const std::string& wid,
                                    const std::vector<std::string>& keep)
{
    if (patch.empty())
        return patch;
    // No tree here (setup/commit filters on projeny-generated patches):
    // plain labels keep their raw paths.
    std::vector<PBlock> blocks = parse_patch(patch, wid, "");
    // All touched paths in the patch (for file/dir swap detection below).
    std::vector<std::string> touched;
    for (auto& b : blocks) {
        VcsFailure f = failure_for_block(b, wid);
        for (auto& rel : f.paths) {
            if (!rel.empty() &&
                std::find(touched.begin(), touched.end(), rel) == touched.end())
                touched.push_back(rel);
        }
    }
    auto is_prefix_path = [](const std::string& pre, const std::string& full) {
        return full.size() > pre.size() &&
               full.compare(0, pre.size(), pre) == 0 &&
               full[pre.size()] == '/';
    };
    // `keep` may hold directories (projeny rm/add take dirs): a patch block
    // names files, so a deleted file under a pending-removed (or
    // rename-source) dir is kept via under_path semantics, as
    // is_tracked_path does.
    auto is_kept = [&keep, &is_prefix_path](const std::string& rel) {
        for (auto& k : keep) {
            if (k.empty())
                continue;
            if (rel == k || is_prefix_path(k, rel))
                return true;
        }
        return false;
    };
    std::string out;
    for (auto& b : blocks) {
        bool pure_delete = b.is_deleted && !b.is_rename && !b.is_new &&
                           !b.is_combined;
        if (pure_delete) {
            // Deleted path: old_rel for ---/+++-style blocks; for blocks
            // without ---/+++ (mode-only/empty fallbacks) the display path
            // doubles as the deleted side.
            std::string rel = b.old_rel;
            if (rel.empty())
                rel = failure_for_block(b, wid).display;
            if (!is_kept(rel)) {
                // Accidental loss: drop it so setup restores the file —
                // unless it participates in a file/dir swap visible in this
                // same patch (a tracked file replaced by a directory, or a
                // tracked directory replaced by a file). Swaps show as a
                // delete plus an add with a strict prefix relationship in
                // either direction; dropping the delete there would strand
                // the add behind an ENOTDIR failure instead of merging.
                bool swap = false;
                for (auto& t : touched) {
                    if (t != rel &&
                        (is_prefix_path(rel, t) || is_prefix_path(t, rel))) {
                        swap = true;
                        break;
                    }
                }
                if (!swap)
                    continue;
            }
        }
        out += b.raw;
    }
    return out;
}

std::vector<std::string> vcs_binary_add_paths(const std::string& patch,
                                              const std::string& wid)
{
    std::vector<std::string> out;
    if (patch.empty())
        return out;
    // No tree here (commit's filter on a projeny-generated patch): plain
    // labels keep their raw paths.
    for (auto& b : parse_patch(patch, wid, "")) {
        if (b.is_combined || b.new_rel.empty())
            continue;
        // Tracked binaries: payload-carrying adds, and EVERY binary rename
        // destination (payload-free pure renames included). Commit re-derives
        // its diff against the raw archive, which predates every committed
        // rename, so a committed binary rename whose bytes changed re-derives
        // as delete+add (binaries never similarity-pair); without the
        // destination here that add is dropped as untracked and the committed
        // file silently vanishes on the next setup. Where pairing re-finds
        // the rename instead, the extra entry is harmless: it only re-covers
        // a path the stored patch already carries.
        bool tracked = (b.is_binary && b.binary_has_payload && b.is_new &&
                        !b.is_rename) ||
                       (b.is_binary && b.is_rename);
        if (tracked &&
            std::find(out.begin(), out.end(), b.new_rel) == out.end())
            out.push_back(b.new_rel);
    }
    return out;
}

// Shared implementation of vcs_add_paths / vcs_deleted_paths: collect the
// workdir-relative paths of the patch's pure adds (plus rename
// destinations, whose commit-derived diff needs them) or pure deletes
// respectively — deduplicated, in patch order.
static std::vector<std::string> patch_side_paths(const std::string& patch,
                                                 const std::string& wid,
                                                 const std::string& treedir,
                                                 bool adds)
{
    std::vector<std::string> out;
    if (patch.empty())
        return out;
    for (auto& b : parse_patch(patch, wid, treedir)) {
        bool hit;
        if (adds) {
            bool pure_add = b.is_new && !b.is_rename && !b.is_deleted &&
                            !b.is_combined;
            // Rename destinations are tracked too (see the header comment):
            // a committed rename's content can diverge beyond rename
            // detection, in which case commit's re-derived diff (against the
            // raw archive, which predates the rename) is a delete of the old
            // path plus an add of the new one — dropping that add loses the
            // committed file.
            bool rename_new = b.is_rename && !b.is_combined;
            hit = pure_add || rename_new;
        } else {
            hit = b.is_deleted && !b.is_rename && !b.is_new && !b.is_combined;
        }
        if (!hit)
            continue;
        std::string rel = adds ? b.new_rel : b.old_rel;
        if (rel.empty())
            rel = failure_for_block(b, wid).display;
        if (rel.empty() || rel == "<unknown file>" || rel == "<combined diff>" ||
            rel == "<rename>")
            continue;
        if (std::find(out.begin(), out.end(), rel) == out.end())
            out.push_back(rel);
    }
    return out;
}

std::vector<std::string> vcs_add_paths(const std::string& patch,
                                       const std::string& wid,
                                       const std::string& treedir)
{
    return patch_side_paths(patch, wid, treedir, true);
}

std::vector<std::string> vcs_deleted_paths(const std::string& patch,
                                           const std::string& wid,
                                           const std::string& treedir)
{
    return patch_side_paths(patch, wid, treedir, false);
}

std::vector<std::pair<std::string, std::string>> vcs_rename_pairs(
    const std::string& patch, const std::string& wid,
    const std::string& treedir)
{
    std::vector<std::pair<std::string, std::string>> out;
    if (patch.empty())
        return out;
    for (auto& b : parse_patch(patch, wid, treedir)) {
        if (b.is_combined)
            continue;
        // Exactly the two shapes apply_block moves: headered renames
        // (projeny's emitter and `git diff -M` both write `rename from`/
        // `rename to`, and the parser wid-strips those like every other
        // path), plus git-style blocks whose sides disagree
        // (--- a/old +++ b/new), which the applier treats as a rename too.
        // Plain blocks pair nothing: parse_patch collapses their sides to
        // the old name (GNU diff has no rename syntax), so a differing-
        // sides plain block reaches this loop with equal rels and falls to
        // the continue below.
        std::string from, to;
        if (b.is_rename) {
            if (b.rename_from.empty() || b.rename_to.empty())
                continue;
            from = b.rename_from;
            to = b.rename_to;
        } else if (b.has_old && b.has_new && !b.old_rel.empty() &&
                   !b.new_rel.empty() && b.new_rel != b.old_rel) {
            from = b.old_rel;
            to = b.new_rel;
        } else {
            continue;
        }
        if (from.empty() || to.empty() || from == to)
            continue;
        if (std::find(out.begin(), out.end(), std::make_pair(from, to)) ==
            out.end())
            out.push_back({from, to});
    }
    return out;
}

namespace {
bool vcs_is_prefix_path(const std::string& pre, const std::string& full)
{
    return full.size() > pre.size() &&
           full.compare(0, pre.size(), pre) == 0 &&
           full[pre.size()] == '/';
}

bool vcs_is_kept_path(const std::vector<std::string>& keep,
                      const std::string& rel)
{
    for (auto& k : keep) {
        if (k.empty())
            continue;
        if (rel == k || vcs_is_prefix_path(k, rel))
            return true;
    }
    return false;
}
} // namespace

std::string vcs_drop_adds_not_in(const std::string& patch,
                                 const std::string& wid,
                                 const std::vector<std::string>& keep)
{
    if (patch.empty())
        return patch;
    // No tree here (commit's filter on a projeny-generated patch): plain
    // labels keep their raw paths.
    std::vector<PBlock> blocks = parse_patch(patch, wid, "");
    // `keep` may hold directories (projeny add takes dirs): an add under a
    // pending-added (or rename-destination) dir is kept via under_path
    // semantics, as is_tracked_path does.
    std::string out;
    for (auto& b : blocks) {
        bool pure_add = b.is_new && !b.is_rename && !b.is_deleted &&
                        !b.is_combined;
        if (pure_add) {
            std::string rel = b.new_rel;
            if (rel.empty())
                rel = failure_for_block(b, wid).display;
            if (!vcs_is_kept_path(keep, rel))
                continue; // untracked file: leave it out of the patch
        }
        out += b.raw;
    }
    return out;
}

std::string vcs_drop_binary_adds_not_in(const std::string& patch,
                                        const std::string& wid,
                                        const std::vector<std::string>& keep)
{
    if (patch.empty())
        return patch;
    // No tree here (commit's filter on a projeny-generated patch): plain
    // labels keep their raw paths.
    std::vector<PBlock> blocks = parse_patch(patch, wid, "");
    // `keep` may hold directories (projeny add takes dirs): a binary add
    // under a pending-added (or rename-destination) dir is kept via
    // under_path semantics, as is_tracked_path does.
    auto is_prefix_path = [](const std::string& pre, const std::string& full) {
        return full.size() > pre.size() &&
               full.compare(0, pre.size(), pre) == 0 &&
               full[pre.size()] == '/';
    };
    auto is_kept_binary = [&keep, &is_prefix_path](const std::string& rel) {
        for (auto& k : keep) {
            if (k.empty())
                continue;
            if (rel == k || is_prefix_path(k, rel))
                return true;
        }
        return false;
    };
    std::string out;
    for (auto& b : blocks) {
        if (b.is_binary && b.binary_has_payload && b.is_new && !b.is_rename) {
            if (!is_kept_binary(b.new_rel))
                continue; // untracked binary: leave it out of the patch
        }
        out += b.raw;
    }
    return out;
}

namespace {

struct Change {
    size_t base_start, base_end; // [start,end) in base lines
    std::vector<std::string> fresh; // replacement lines from this side
};

std::vector<Change> changes_from(const std::vector<std::string>& base,
                                 const std::vector<std::string>& side)
{
    std::vector<Op> script = myers_lines(base, side);
    std::vector<Change> out;
    size_t i = 0, bpos = 0;
    while (i < script.size()) {
        if (script[i].kind == ' ') {
            ++i;
            ++bpos;
            continue;
        }
        size_t s = bpos;
        std::vector<std::string> fresh;
        while (i < script.size() && script[i].kind != ' ') {
            if (script[i].kind == '-')
                ++bpos;
            else if (script[i].kind == '+')
                fresh.push_back(script[i].line);
            ++i;
        }
        out.push_back({s, bpos, fresh});
    }
    return out;
}

} // namespace

bool vcs_detect_displaced_regions(
    const std::string& base_bytes, const std::string& merged_bytes,
    const std::vector<std::pair<size_t, size_t>>& keep_ranges)
{
    FileLines base = split_content(base_bytes);
    FileLines merged = split_content(merged_bytes);
    // The same Myers script the three-way merge itself is built from, taken
    // between the reconstructed old side and the merged result, so the walk
    // below replays the merge output exactly (each change's fresh lines are
    // the merged lines for that base range).
    std::vector<Change> script = changes_from(base.lines, merged.lines);
    if (script.empty())
        return false; // line-identical: nothing was displaced anywhere
    auto kept = [&keep_ranges](size_t s, size_t e) {
        for (const auto& r : keep_ranges)
            if (s < r.second && r.first < e)
                return true;
        return false;
    };
    for (const Change& c : script) {
        if (kept(c.base_start, c.base_end))
            continue; // a hunk pre-image the merge decided on: inside there
                      // the reverse's success is positive evidence that the
                      // workdir matched base+patch exactly, so the merged
                      // lines (resolution or markers) are trusted and never
                      // read as a displacement.
        // Outside every pre-image the merge's base was the workdir's own
        // bytes, so this changed range is the workdir's outside-pre-image
        // content being replaced by the merged (moved-chain) content. Those
        // bytes are indistinguishable from stale committed content — the
        // true old base is unreconstructable there — so restoring them would
        // revert the upstream move as often as it preserves uncommitted
        // work. Report the displacement and keep the merged lines: the
        // caller flags the file for the user to inspect.
        if (c.base_end - c.base_start != c.fresh.size())
            return true;
        for (size_t k = 0; k < c.fresh.size(); ++k) {
            if (c.fresh[k] != base.lines[c.base_start + k])
                return true;
        }
    }
    return false;
}

bool vcs_merge_one_file(const std::string& base_file, const std::string& ours_file,
                        const std::string& theirs_file, const std::string& dst_path,
                        const std::string& dst_root)
{
    // Symlink-ancestor safety (no check needed here, by construction):
    // every caller passes a dst inside a tool-created temp tree (setup and
    // rebase merges), never a user-controlled dir. Symlinks inside such a
    // tree can only come from tarballs and patches, both of which reject
    // absolute and ".."-carrying link targets up front, so every link
    // resolves inside the tree: writing through one cannot escape it.
    // (Direct patch application to user dirs goes through apply_block and
    // the conflict writers instead, which do check — see creatable_under
    // and confined_for_write.)
    bool base_e = path_exists(base_file);
    bool ours_e = path_exists(ours_file);
    bool theirs_e = path_exists(theirs_file);

    // Directories and special files (FIFOs, sockets, devices) cannot be read
    // as file content: read_file_bytes would die (EISDIR) or hang forever
    // (FIFO open blocks). Any side that is neither a symlink nor a regular
    // file becomes a clean conflict with a placeholder instead.
    auto side_kind = [](const std::string& f, bool exists) -> int {
        // 0 missing, 1 symlink, 2 regular, 3 dir/special.
        if (!exists)
            return 0;
        struct stat st;
        if (lstat(f.c_str(), &st) != 0)
            return 0;
        if (S_ISLNK(st.st_mode))
            return 1;
        if (S_ISREG(st.st_mode))
            return 2;
        return 3;
    };
    int bk = side_kind(base_file, base_e);
    int okind = side_kind(ours_file, ours_e);
    int tkind = side_kind(theirs_file, theirs_e);
    if (bk == 3 || okind == 3 || tkind == 3) {
        // File/directory (or special-file) swaps cannot be line-merged.
        // Like git's file/directory conflicts: keep the local (theirs) entry
        // when it exists so no uncommitted user data is silently dropped,
        // and always report a conflict for manual resolution. Only when
        // neither side exists (both deleted a former dir) is it clean.
        auto keep_side = [&](const std::string& src, int k) {
            make_dirs(dirname_of(dst_path));
            remove_recursive(dst_path);
            if (k == 1) {
                std::string target = read_link_target(src);
                check_patch_link_target(dst_root, dst_path, target);
                if (symlink(target.c_str(), dst_path.c_str()) != 0)
                    die("cannot create symlink '" + dst_path +
                        "': " + strerror(errno));
                return;
            }
            if (k == 2) {
                copy_file_bytes(src, dst_path);
                struct stat sst;
                if (lstat(src.c_str(), &sst) == 0 && S_ISREG(sst.st_mode)) {
                    if (chmod(dst_path.c_str(),
                              (mode_t)(sst.st_mode & 07777)) != 0)
                        die("cannot set permissions on '" + dst_path +
                            "': " + strerror(errno));
                }
                return;
            }
            // Directories (and FIFO/socket survivors) copy with cp -a, which
            // recreates them without following or blocking.
            copy_recursive(src, dst_path);
        };
        if (tkind != 0) {
            keep_side(theirs_file, tkind);
            return false;
        }
        if (okind != 0) {
            keep_side(ours_file, okind);
            return false;
        }
        remove_recursive(dst_path);
        return true;
    }

    // Symlink-aware helpers: lstat first so links are compared by target
    // string, never by dereferenced bytes. A link vs file (or differing
    // targets) is always a content mismatch.
    auto is_link = [](const std::string& f) -> bool {
        struct stat st;
        if (lstat(f.c_str(), &st) != 0)
            return false;
        return S_ISLNK(st.st_mode);
    };
    auto read_target = [](const std::string& f) -> std::string {
        return read_link_target(f);
    };
    // Copy src to dst preserving symlink-ness and permission bits, so a
    // clean merge never introduces spurious mode changes (which the next
    // commit would otherwise report as uncommitted work). Symlink targets
    // are validated exactly like patch/tar links so a malicious merge
    // cannot plant an escaping link. Timestamps come along too, so clean
    // merges of unmodified files don't stamp "now" and trigger rebuilds.
    auto place = [&](const std::string& src) {
        if (src.empty() || !path_exists(src)) {
            unlink(dst_path.c_str());
            return;
        }
        make_dirs(dirname_of(dst_path));
        struct stat sst;
        if (lstat(src.c_str(), &sst) == 0 && S_ISLNK(sst.st_mode)) {
            std::string target = read_target(src);
            check_patch_link_target(dst_root, dst_path, target);
            unlink(dst_path.c_str());
            if (symlink(target.c_str(), dst_path.c_str()) != 0)
                die("cannot create symlink '" + dst_path +
                    "': " + strerror(errno));
            preserve_file_times(src, dst_path);
            return;
        }
        copy_file_bytes(src, dst_path);
        if (lstat(src.c_str(), &sst) == 0 && S_ISREG(sst.st_mode)) {
            if (chmod(dst_path.c_str(), (mode_t)(sst.st_mode & 07777)) != 0)
                die("cannot set permissions on '" + dst_path +
                    "': " + strerror(errno));
        }
        preserve_file_times(src, dst_path);
    };
    auto exec_flag = [](const std::string& f) -> int {
        struct stat st;
        if (lstat(f.c_str(), &st) != 0 || !S_ISREG(st.st_mode))
            return -1;
        return (st.st_mode & 0111) ? 1 : 0;
    };
    // Desired executable bit for a freshly written merge result. Three-way
    // rule: agreement wins; a chmod on exactly one side wins; divergent
    // chmods keep ours. Missing/non-regular sides vote -1 and are ignored.
    // NOTE: sample this BEFORE writing dst: every in-place caller
    // (setup, conflicted setup, rebase) merges with ours_file == dst_path,
    // so voting after the write would read back the fresh 0666&~umask mode
    // and mistake it for an upstream chmod -x.
    auto merged_exec_want = [&]() -> int {
        int bo = exec_flag(base_file), oo = exec_flag(ours_file),
            to = exec_flag(theirs_file);
        if (oo == to && oo >= 0)
            return oo;
        if (bo == oo && to >= 0)
            return to;
        if (bo == to && oo >= 0)
            return oo;
        if (oo >= 0)
            return oo;
        if (to >= 0)
            return to;
        if (bo >= 0)
            return bo;
        return -1;
    };
    // Full permission template for a freshly written merge result. Prefers
    // ours (which aliases dst in every in-place caller), then theirs, then
    // base, so restrictive modes survive: 0700 stays 0700, 0640 stays 0640.
    // Masked with 07777 so suid/sgid/sticky survive local merges; staged
    // package/extract payloads strip them separately (copy_path_preserving
    // uses 0777). Sample BEFORE writing dst for the same aliasing reason
    // as merged_exec_want below. Falls back to 0644 for brand-new conflict
    // files with no regular side to sample.
    auto merged_mode_template = [&]() -> mode_t {
        struct stat st;
        if (stat(ours_file.c_str(), &st) == 0 && S_ISREG(st.st_mode))
            return (mode_t)(st.st_mode & 07777);
        if (stat(theirs_file.c_str(), &st) == 0 && S_ISREG(st.st_mode))
            return (mode_t)(st.st_mode & 07777);
        if (stat(base_file.c_str(), &st) == 0 && S_ISREG(st.st_mode))
            return (mode_t)(st.st_mode & 07777);
        return (mode_t)0644;
    };
    // Restore the full mode on a freshly written merge result at `dst`
    // to the pre-sampled `want` exec vote applied onto the pre-sampled
    // `tmpl` permission template (-1 vote: leave alone). Line merges and
    // conflict-marker writes go through write_file_bytes (0666 & ~umask),
    // so without this a merge of an executable file silently drops +x and
    // the next commit would record a spurious mode change. Hardcoding
    // 0755/0644 here would widen 0700->0755, leak 0640->0644, and drop
    // suid/sgid/sticky; instead the rw (and special) bits come from the
    // template while only the exec bits follow the vote:
    //   want==1 and template already exec -> keep template exactly
    //     (0700 stays 0700);
    //   want==1 and template non-exec -> template | 0111
    //     (0640->0751, 0644->0755; rw bits preserved);
    //   want==0 -> template & ~0111
    //     (0755->0644, 0700->0600, 0750->0640; rw bits preserved).
    auto restore_merged_exec = [&](const std::string& dst, int want,
                                   mode_t tmpl) {
        if (want < 0)
            return;
        struct stat dst_st;
        if (lstat(dst.c_str(), &dst_st) != 0 || !S_ISREG(dst_st.st_mode))
            return;
        tmpl = (mode_t)(tmpl & 07777);
        mode_t m;
        if (want) {
            if (tmpl & 0111)
                m = tmpl;
            else
                m = (mode_t)(tmpl | 0111);
        } else {
            m = (mode_t)(tmpl & ~0111);
        }
        if ((dst_st.st_mode & 07777) != m) {
            if (chmod(dst.c_str(), m) != 0)
                die("cannot set permissions on '" + dst + "': " +
                    strerror(errno));
        }
    };
    auto conflict_text = [](const std::string& o, const std::string& t) {
        std::string out = "<<<<<<< projeny (new setup)\n" + o;
        if (!out.empty() && out.back() != '\n')
            out += "\n";
        out += "=======\n" + t;
        if (!out.empty() && out.back() != '\n')
            out += "\n";
        out += ">>>>>>> projeny (local changes)\n";
        return out;
    };

    // Binary (NUL-bearing) sides merge byte-wise, never line-wise: markers
    // would corrupt binary content. Agreement wins; a change on exactly one
    // side wins; divergent changes keep the theirs (local) bytes so no
    // uncommitted user data is silently dropped, and report a conflict for
    // manual resolution. Symlink-mixed cases (a link on any side while a
    // regular side carries NULs) also keep theirs and conflict: links
    // compare by target string and never line-merge against binary bytes.
    {
        auto has_nul = [](const std::string& f, int k) -> bool {
            if (k != 2)
                return false;
            std::string data = read_file_bytes(f);
            return data.find(char(0)) != std::string::npos;
        };
        bool any_binary =
            has_nul(base_file, bk) || has_nul(ours_file, okind) ||
            has_nul(theirs_file, tkind);
        if (any_binary) {
            bool any_link = (bk == 1 || okind == 1 || tkind == 1);
            int ew = merged_exec_want();
            mode_t tm = merged_mode_template();
            auto keep_theirs_conflict = [&]() -> bool {
                if (tkind != 0) {
                    place(theirs_file);
                } else if (okind != 0) {
                    place(ours_file);
                } else {
                    remove_recursive(dst_path);
                }
                return false;
            };
            if (any_link)
                return keep_theirs_conflict();
            auto read_opt = [](const std::string& f, int k,
                               std::string* out) -> bool {
                if (k == 0) {
                    out->clear();
                    return false;
                }
                *out = read_file_bytes(f);
                return true;
            };
            std::string b, o, t;
            bool be = read_opt(base_file, bk, &b);
            bool oe = read_opt(ours_file, okind, &o);
            bool te = read_opt(theirs_file, tkind, &t);
            bool clean = false;
            std::string winner;
            bool delete_winner = false;
            if (oe && te && o == t) {
                winner = ours_file;
                clean = true;
            } else if (be && oe && b == o) {
                // Base == ours: take theirs (may be a deletion).
                if (!te) {
                    delete_winner = true;
                } else {
                    winner = theirs_file;
                }
                clean = true;
            } else if (be && te && b == t) {
                // Base == theirs: take ours (may be a deletion).
                if (!oe) {
                    delete_winner = true;
                } else {
                    winner = ours_file;
                }
                clean = true;
            } else if (!be && !oe && !te) {
                return true; // nothing anywhere (defensive)
            } else if (!be) {
                // Added on one or both sides without a base.
                if (oe && !te) {
                    winner = ours_file;
                    clean = true;
                } else if (!oe && te) {
                    winner = theirs_file;
                    clean = true;
                } else if (oe && te) {
                    return keep_theirs_conflict();
                }
            } else if (!oe && !te) {
                // Deleted on both sides.
                remove_recursive(dst_path);
                return true;
            } else if (!oe || !te) {
                // Deleted on one side, changed on the other.
                const std::string& kept = oe ? o : t;
                if (kept == b) {
                    remove_recursive(dst_path);
                    return true;
                }
                return keep_theirs_conflict();
            } else {
                return keep_theirs_conflict();
            }
            if (clean) {
                if (delete_winner) {
                    remove_recursive(dst_path);
                    return true;
                }
                // place() preserves the winner's bytes, mode, and
                // timestamps, so clean binary merges never look modified.
                place(winner);
                // A fresh binary blob takes the merged exec vote (a chmod on
                // exactly one side still wins for binaries).
                restore_merged_exec(dst_path, ew, tm);
                return true;
            }
            return keep_theirs_conflict();
        }
    }

    if (!base_e) {
        // File is new on at least one side. Compare symlink-ness first:
        // links by target string, regular files by bytes. Link vs file is
        // always a mismatch.
        if (ours_e && theirs_e) {
            bool o_link = is_link(ours_file);
            bool t_link = is_link(theirs_file);
            if (o_link || t_link) {
                if (o_link && t_link) {
                    std::string ot = read_target(ours_file);
                    std::string tt = read_target(theirs_file);
                    if (ot == tt) {
                        place(ours_file);
                        return true;
                    }
                }
                std::string o = o_link ? read_target(ours_file)
                                       : read_file_bytes(ours_file);
                std::string t = t_link ? read_target(theirs_file)
                                       : read_file_bytes(theirs_file);
                if ((!o_link && o.find('\0') != std::string::npos) ||
                    (!t_link && t.find('\0') != std::string::npos))
                    die("cannot merge binary files; binary files are not supported");
                make_dirs(dirname_of(dst_path));
                // Conflict becomes a regular file with markers; any
                // pre-existing symlink at dst is replaced.
                // Sample mode/vote before the unlink+write: ours may alias
                // dst, so sampling after would read the fresh 0666 mode.
                int ew_link = merged_exec_want();
                mode_t tm_link = merged_mode_template();
                unlink(dst_path.c_str());
                write_file_bytes(dst_path, conflict_text(o, t));
                restore_merged_exec(dst_path, ew_link, tm_link);
                return false;
            }
            std::string o = read_file_bytes(ours_file);
            std::string t = read_file_bytes(theirs_file);
            if (o.find('\0') != std::string::npos ||
                t.find('\0') != std::string::npos)
                die("cannot merge binary files; binary files are not supported");
            if (o == t) {
                place(ours_file);
                return true;
            }
            make_dirs(dirname_of(dst_path));
            int ew_new = merged_exec_want();
            mode_t tm_new = merged_mode_template();
            unlink(dst_path.c_str());
            write_file_bytes(dst_path, conflict_text(o, t));
            restore_merged_exec(dst_path, ew_new, tm_new);
            return false;
        }
        place(ours_e ? ours_file : theirs_file);
        return true;
    }
    if (!ours_e && !theirs_e) {
        unlink(dst_path.c_str());
        return true;
    }
    if (!ours_e || !theirs_e) {
        std::string kept = ours_e ? ours_file : theirs_file;
        bool k_link = is_link(kept);
        bool b_link = is_link(base_file);
        if (k_link || b_link) {
            std::string kd = k_link ? read_target(kept) : read_file_bytes(kept);
            std::string bd = b_link ? read_target(base_file) : read_file_bytes(base_file);
            if ((!k_link && kd.find('\0') != std::string::npos) ||
                (!b_link && bd.find('\0') != std::string::npos))
                die("cannot merge binary files; binary files are not supported");
            bool same = (k_link == b_link) && (kd == bd);
            if (same) {
                unlink(dst_path.c_str());
                return true;
            }
            make_dirs(dirname_of(dst_path));
            std::string out;
            if (!ours_e) {
                out = "<<<<<<< projeny (new setup: file deleted)\n=======\n" + kd;
                if (!out.empty() && out.back() != '\n')
                    out += "\n";
                out += ">>>>>>> projeny (local changes)\n";
            } else {
                out = "<<<<<<< projeny (new setup)\n" + kd;
                if (!out.empty() && out.back() != '\n')
                    out += "\n";
                out += "=======\n>>>>>>> projeny (local changes: file deleted)\n";
            }
            int ew_dell = merged_exec_want();
            mode_t tm_dell = merged_mode_template();
            unlink(dst_path.c_str());
            write_file_bytes(dst_path, out);
            restore_merged_exec(dst_path, ew_dell, tm_dell);
            return false;
        }
        std::string k = read_file_bytes(kept);
        std::string b = read_file_bytes(base_file);
        if (k.find('\0') != std::string::npos ||
            b.find('\0') != std::string::npos)
            die("cannot merge binary files; binary files are not supported");
        if (k == b) {
            unlink(dst_path.c_str());
            return true;
        }
        make_dirs(dirname_of(dst_path));
        std::string out;
        if (!ours_e) {
            out = "<<<<<<< projeny (new setup: file deleted)\n=======\n" + k;
            if (!out.empty() && out.back() != '\n')
                out += "\n";
            out += ">>>>>>> projeny (local changes)\n";
        } else {
            out = "<<<<<<< projeny (new setup)\n" + k;
            if (!out.empty() && out.back() != '\n')
                out += "\n";
            out += "=======\n>>>>>>> projeny (local changes: file deleted)\n";
        }
        int ew_del = merged_exec_want();
        mode_t tm_del = merged_mode_template();
        unlink(dst_path.c_str());
        write_file_bytes(dst_path, out);
        restore_merged_exec(dst_path, ew_del, tm_del);
        return false;
    }
    // All three exist: lstat first. If any side is a symlink, compare by
    // link-target strings (link vs file is always a mismatch); only when
    // all three are regular files compare dereferenced bytes. Symlink
    // conflicts are reported with target strings as marker content and
    // never attempt line-level merging.
    {
        bool b_link = is_link(base_file);
        bool o_link = is_link(ours_file);
        bool t_link = is_link(theirs_file);
        if (b_link || o_link || t_link) {
            std::string b_s = b_link ? read_target(base_file) : read_file_bytes(base_file);
            std::string o_s = o_link ? read_target(ours_file) : read_file_bytes(ours_file);
            std::string t_s = t_link ? read_target(theirs_file) : read_file_bytes(theirs_file);
            if ((!b_link && b_s.find('\0') != std::string::npos) ||
                (!o_link && o_s.find('\0') != std::string::npos) ||
                (!t_link && t_s.find('\0') != std::string::npos))
                die("cannot merge binary files; binary files are not supported");
            bool ot_eq = (o_link == t_link) && (o_s == t_s);
            if (ot_eq) {
                if (!o_link && !t_link && !b_link) {
                    int bo = exec_flag(base_file), oo = exec_flag(ours_file),
                        to = exec_flag(theirs_file);
                    if (oo == to || to < 0)
                        place(ours_file);
                    else if (bo == oo)
                        place(theirs_file);
                    else
                        place(ours_file);
                } else {
                    place(ours_file);
                }
                return true;
            }
            bool bo_eq = (b_link == o_link) && (b_s == o_s);
            if (bo_eq) {
                place(theirs_file);
                return true;
            }
            bool bt_eq = (b_link == t_link) && (b_s == t_s);
            if (bt_eq) {
                place(ours_file);
                return true;
            }
            make_dirs(dirname_of(dst_path));
            int ew_sym = merged_exec_want();
            mode_t tm_sym = merged_mode_template();
            unlink(dst_path.c_str());
            write_file_bytes(dst_path, conflict_text(o_s, t_s));
            restore_merged_exec(dst_path, ew_sym, tm_sym);
            return false;
        }
    }
    std::string bdata = read_file_bytes(base_file);
    std::string odata = read_file_bytes(ours_file);
    std::string tdata = read_file_bytes(theirs_file);
    if (bdata.find('\0') != std::string::npos ||
        odata.find('\0') != std::string::npos ||
        tdata.find('\0') != std::string::npos)
        die("cannot merge binary files; binary files are not supported");
    if (odata == tdata) {
        // Same bytes: merge the executable bit three-way (a chmod on exactly
        // one side wins; agreement wins).
        int bo = exec_flag(base_file), oo = exec_flag(ours_file),
            to = exec_flag(theirs_file);
        if (oo == to || to < 0)
            place(ours_file);
        else if (bo == oo)
            place(theirs_file);
        else
            place(ours_file);
        return true;
    }
    if (bdata == odata) {
        place(theirs_file);
        return true;
    }
    if (bdata == tdata) {
        place(ours_file);
        return true;
    }
    FileLines base = split_content(bdata);
    FileLines ours = split_content(odata);
    FileLines theirs = split_content(tdata);
    std::vector<Change> co = changes_from(base.lines, ours.lines);
    std::vector<Change> ct = changes_from(base.lines, theirs.lines);
    std::vector<std::string> merged;
    bool clean = true;
    size_t i = 0, p = 0, q = 0;
    // One side's view of the base range [s,e): base lines with every
    // not-yet-consumed change of that side that intersects the range
    // spliced in. Used by the wholesale-swallow conflicts below, where a
    // coarse diff (e.g. the bounded-Myers wholesale fallback on two
    // heavily-drifted generated files) hands the merge one giant change on
    // one side while the other side's changes sit inside its range: taking
    // the giant side's fresh lines alone would silently drop those edits,
    // so the overlap must become a conflict that shows both views.
    // `qi` advances past every change the view consumed; changes that
    // straddle the range boundary are clamped (they cannot be represented
    // fully inside the range and must never be re-consumed by the walk).
    auto view_of_range = [&](const std::vector<Change>& chs, size_t& qi,
                             size_t s, size_t e) {
        std::vector<std::string> out;
        size_t k = s;
        while (k < e) {
            if (qi < chs.size() && chs[qi].base_start < e &&
                chs[qi].base_end > k) {
                size_t cs = chs[qi].base_start, ce = chs[qi].base_end;
                if (cs > k)
                    for (size_t t = k; t < cs; ++t)
                        out.push_back(base.lines[t]);
                if (cs >= s && ce <= e) {
                    for (auto& l : chs[qi].fresh)
                        out.push_back(l);
                } else {
                    // Straddles the range boundary: keep the base lines it
                    // replaces (clamped) so the range view stays complete.
                    for (size_t t = cs < s ? s : cs; t < (ce > e ? e : ce);
                         ++t)
                        out.push_back(base.lines[t]);
                }
                k = ce > e ? e : ce;
                ++qi;
                continue;
            }
            out.push_back(base.lines[k]);
            ++k;
        }
        return out;
    };
    // Whether any change from `qi` on intersects [s,e) (lists are sorted by
    // base_start and internally non-overlapping).
    auto overlaps_ahead = [](const std::vector<Change>& chs, size_t qi,
                             size_t s, size_t e) {
        for (size_t t = qi; t < chs.size() && chs[t].base_start < e; ++t)
            if (chs[t].base_end > s)
                return true;
        return false;
    };
    // Source of the trailing newline when clean (resolved after the loop).
    while (i < base.lines.size() || p < co.size() || q < ct.size()) {
        // Next change boundaries at/after i.
        Change* c1 = nullptr;
        Change* c2 = nullptr;
        if (p < co.size() && co[p].base_start <= i &&
            (co[p].base_end > i || co[p].base_start == i))
            c1 = &co[p];
        else if (p < co.size() && co[p].base_start > i &&
                 (q >= ct.size() || co[p].base_start <= ct[q].base_start))
            c1 = nullptr; // gap first
        if (q < ct.size() && ct[q].base_start <= i &&
            (ct[q].base_end > i || ct[q].base_start == i))
            c2 = &ct[q];
        // Determine next event position.
        size_t next = base.lines.size();
        if (p < co.size() && co[p].base_start > i)
            next = co[p].base_start < next ? co[p].base_start : next;
        if (q < ct.size() && ct[q].base_start > i)
            next = ct[q].base_start < next ? ct[q].base_start : next;
        if (!c1 && !c2) {
            // Gap: copy base lines up to next (or EOF), unless a change
            // starts exactly at i (handled below as insertion).
            bool ins1 = p < co.size() && co[p].base_start == i &&
                        co[p].base_end == i && !co[p].fresh.empty();
            bool ins2 = q < ct.size() && ct[q].base_start == i &&
                        ct[q].base_end == i && !ct[q].fresh.empty();
            if (ins1 || ins2) {
                // Insertion(s) at gap i.
                if (ins1 && ins2) {
                    if (co[p].fresh == ct[q].fresh) {
                        for (auto& l : co[p].fresh)
                            merged.push_back(l);
                    } else {
                        clean = false;
                        merged.push_back("<<<<<<< projeny (new setup)");
                        for (auto& l : co[p].fresh)
                            merged.push_back(l);
                        merged.push_back("=======");
                        for (auto& l : ct[q].fresh)
                            merged.push_back(l);
                        merged.push_back(">>>>>>> projeny (local changes)");
                    }
                    ++p;
                    ++q;
                    continue;
                } else if (ins1) {
                    for (auto& l : co[p].fresh)
                        merged.push_back(l);
                    ++p;
                    continue;
                } else {
                    for (auto& l : ct[q].fresh)
                        merged.push_back(l);
                    ++q;
                    continue;
                }
            }
            while (i < next) {
                merged.push_back(base.lines[i]);
                ++i;
            }
            // Changes starting at `next` (== i now) loop around.
            if (i >= base.lines.size() && p >= co.size() && q >= ct.size())
                break;
            // Avoid infinite loop when next == i but no insertion matched
            // (means a non-insertion change starts at i; fall through).
            if (next > i)
                continue;
        }
        // Refresh covering changes at i.
        c1 = nullptr;
        c2 = nullptr;
        if (p < co.size() && co[p].base_start <= i && co[p].base_end > i)
            c1 = &co[p];
        else if (p < co.size() && co[p].base_start == i && co[p].base_end == i) {
            // Insertion handled above; if we reach here one side had a
            // non-insertion at i and the other an insertion: merge as overlap.
            c1 = &co[p];
        }
        if (q < ct.size() && ct[q].base_start <= i && ct[q].base_end > i)
            c2 = &ct[q];
        else if (q < ct.size() && ct[q].base_start == i && ct[q].base_end == i)
            c2 = &ct[q];
        if (c1 && !c2) {
            // Ours changed this region and theirs did not — unless a later
            // theirs-change sits inside this range. That happens when the
            // ours-diff is coarse (bounded-Myers wholesale fallback) and
            // would silently drop theirs' edits, so conflict over the whole
            // range instead, splicing theirs' changes into its view.
            if (overlaps_ahead(ct, q, c1->base_start, c1->base_end)) {
                size_t tq = q;
                std::vector<std::string> tv2 =
                    view_of_range(ct, tq, c1->base_start, c1->base_end);
                clean = false;
                merged.push_back("<<<<<<< projeny (new setup)");
                for (auto& l : c1->fresh)
                    merged.push_back(l);
                merged.push_back("=======");
                for (auto& l : tv2)
                    merged.push_back(l);
                merged.push_back(">>>>>>> projeny (local changes)");
                i = c1->base_end;
                ++p;
                q = tq;
                continue;
            }
            for (auto& l : c1->fresh)
                merged.push_back(l);
            i = c1->base_end;
            ++p;
        } else if (!c1 && c2) {
            // Symmetric: theirs changed this region and a later ours-change
            // sits inside the range.
            if (overlaps_ahead(co, p, c2->base_start, c2->base_end)) {
                size_t tp = p;
                std::vector<std::string> ov2 =
                    view_of_range(co, tp, c2->base_start, c2->base_end);
                clean = false;
                merged.push_back("<<<<<<< projeny (new setup)");
                for (auto& l : ov2)
                    merged.push_back(l);
                merged.push_back("=======");
                for (auto& l : c2->fresh)
                    merged.push_back(l);
                merged.push_back(">>>>>>> projeny (local changes)");
                i = c2->base_end;
                ++q;
                p = tp;
                continue;
            }
            for (auto& l : c2->fresh)
                merged.push_back(l);
            i = c2->base_end;
            ++q;
        } else if (c1 && c2) {
            size_t u_end = c1->base_end > c2->base_end ? c1->base_end : c2->base_end;
            // Ours/theirs versions of the union range: each is the chunk's
            // fresh lines (plus base tail lines spliced in below).
            std::vector<std::string> ov = c1->fresh, tv = c2->fresh;
            // For overlapping ranges with different extents, splice base tail
            // lines the shorter side does not cover so both versions span the
            // union (diff3 semantics for adjacent-but-unequal edits).
            if (c1->base_end < u_end) {
                std::vector<std::string> ext(ov);
                for (size_t k = c1->base_end; k < u_end; ++k)
                    ext.push_back(base.lines[k]);
                ov.swap(ext);
            }
            if (c2->base_end < u_end) {
                std::vector<std::string> ext(tv);
                for (size_t k = c2->base_end; k < u_end; ++k)
                    ext.push_back(base.lines[k]);
                tv.swap(ext);
            }
            if (ov == tv) {
                for (auto& l : ov)
                    merged.push_back(l);
            } else {
                clean = false;
                merged.push_back("<<<<<<< projeny (new setup)");
                for (auto& l : ov)
                    merged.push_back(l);
                merged.push_back("=======");
                for (auto& l : tv)
                    merged.push_back(l);
                merged.push_back(">>>>>>> projeny (local changes)");
            }
            i = u_end;
            ++p;
            ++q;
        } else {
            // No covering change but loop did not advance (e.g. change
            // starts beyond i and next==i miscomputed): copy one line.
            if (i < base.lines.size()) {
                merged.push_back(base.lines[i]);
                ++i;
            } else {
                break;
            }
        }
    }
    make_dirs(dirname_of(dst_path));
    // Sample the exec vote before any write: ours may alias dst (all
    // in-place merges pass ours_file == dst_path).
    int exec_want = merged_exec_want();
    mode_t exec_tmpl = merged_mode_template();
    if (!clean) {
        std::string out;
        for (auto& l : merged) {
            out += l;
            out += '\n';
        }
        write_file_bytes(dst_path, out);
        restore_merged_exec(dst_path, exec_want, exec_tmpl);
        return false;
    }
    // Clean: resolve trailing-newline flag three-way on the flag alone.
    bool flag = base.ends_nl;
    if (ours.ends_nl == theirs.ends_nl)
        flag = ours.ends_nl;
    else if (ours.ends_nl == base.ends_nl)
        flag = theirs.ends_nl;
    else if (theirs.ends_nl == base.ends_nl)
        flag = ours.ends_nl;
    write_file_bytes(dst_path, join_content(merged, flag));
    restore_merged_exec(dst_path, exec_want, exec_tmpl);
    return true;
}
