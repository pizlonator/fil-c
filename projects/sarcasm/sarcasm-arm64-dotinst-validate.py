#!/usr/bin/env python3
# The arm64 `.inst` decoder cross-validation battery and fuzz harness (the
# python half of sarcasm-arm64-dotinst-validate.sh). See that script's header
# for the design; this file does the work:
#
#   * reimplements the decoder's acceptance test EXACTLY from the dumped
#     tables (a word is accepted iff some class/group's register-masked form
#     matches), so the checks below exercise the real acceptance predicate;
#   * the BATTERY: every accepted word instantiated over register-field
#     combinations must assemble and disassemble in both binutils;
#   * the COVERAGE: every `.inst` word in the openssl arm64 assembly the
#     sarcasm build compiles must be accepted;
#   * the FUZZ: random words sampled from the SIMD/FP and SVE spaces --
#     accepted words must decode (soundness); gas-decoded SVE words whose
#     mnemonic+shape match a group but that the decoder rejects are holes.
#
# Copyright (c) 2026 Filip Pizlo. All Rights Reserved. (See the shell driver
# for the full license text.)
import json, random, re, subprocess, sys, os, argparse

# register-field instantiation patterns: one-hot-ish values that distinguish
# every field position
INST_PATTERNS = [0, 1, 5, 17, 31]

def fields_of(cls):
    # the NEON classes carry no field list: their register fields are the
    # standard Rd[4:0]/Rn[9:5]/Rm[20:16]/Ra[14:10] subset implied by the mask
    if cls.get('fields'):
        return [(f['pos'], f['width'], f['kind']) for f in cls['fields']]
    mask = cls['reg']
    out = []
    # scan the standard register-field positions high-to-low so wider fields
    # claim their bits before narrower overlapping guesses
    for pos, width in ((20, 5), (9, 5), (14, 4), (10, 4), (4, 5)):
        fm = ((1 << width) - 1) << (pos - width + 1)
        if (mask & fm) == fm:
            out.append((pos, width, 'reg'))
    return out

def instantiate(word, cls):
    # `pos` is the field's HIGH bit (the same convention the decoder uses --
    # the low bit is pos - width + 1); the pattern value shifts to the LOW bit.
    out = [word]
    for pos, width, kind in fields_of(cls):
        low = pos - width + 1
        for v in INST_PATTERNS:
            if v >= (1 << width):
                continue
            out.append(word | (v << low))
    return out

def accept_fn(tables):
    groups = []
    for c in tables['classes']:
        keep = (~c['reg']) & 0xffffffff
        s = set(c['words'])
        groups.append({'keep': keep, 'set': s, 'cls': c['cls'], 'c': c})
    def accept(word):
        for g in groups:
            if (word & g['keep']) in g['set']:
                return g
        return None
    return accept, groups

def run_gas(words, tag, asbin, od, tmp):
    sf = os.path.join(tmp, tag + '.s')
    with open(sf, 'w') as f:
        f.write('.text\n.arch armv8.9-a+sve2+bf16\n.globl _f\n_f:\n')
        for w in words:
            f.write('.inst 0x%08x\n' % w)
    r = subprocess.run([asbin, '-o', os.path.join(tmp, tag + '.o'), sf],
                       capture_output=True, text=True)
    failed = set()
    for line in r.stderr.splitlines():
        m = re.search(r'\.inst\s+0x([0-9a-fA-F]+)', line)
        if m:
            failed.add(int(m.group(1), 16))
    dec = {}
    dis = subprocess.run([od, '-d', os.path.join(tmp, tag + '.o')],
                         capture_output=True, text=True).stdout
    for line in dis.splitlines():
        m = re.match(r'^\s+[0-9a-f]+:\s+([0-9a-f]{8})\s+(.*)$', line)
        if m:
            w = int(m.group(1), 16)
            d = m.group(2).split('//')[0].strip()
            if d.startswith('.inst') or 'undefined' in d:
                continue
            dec[w] = d
    return failed, dec


def decoded_reg_kinds(text):
    # register-kind multiset of a decoded instruction text: z (SVE vectors),
    # p (predicates), g (general-purpose x/w/xzr/sp), v (SIMD&FP scalars
    # d/s/b/h/q). Register lists and memory operands contribute their inner
    # registers; immediates, labels and shifts contribute nothing.
    kinds = []
    body = text
    # strip the mnemonic
    body = body.split(None, 1)[1] if ' ' in body else ''
    for tok in re.findall(r'\{[^}]*\}|\[[^]]*\]|[^\s,]+', body):
        if tok.startswith('{'):
            kinds.extend('z' for _ in re.findall(r'z\d+', tok))
            continue
        if tok.startswith('['):
            inner = tok
            m = re.match(r'^\[\s*(x\d+|w\d+|xzr|wzr|sp)', inner)
            if m:
                kinds.append('g')
            for z in re.findall(r'z\d+', inner):
                kinds.append('z')
            continue
        if re.match(r'^z\d+', tok):
            kinds.append('z')
        elif re.match(r'^p\d+', tok):
            kinds.append('p')
        elif re.match(r'^(x\d+|w\d+|xzr|wzr|sp)$', tok):
            kinds.append('g')
        elif re.match(r'^(d\d+|s\d+|b\d+|h\d+|q\d+|v\d+)', tok):
            kinds.append('v')
        # immediates (#N), labels, shifts: contribute nothing
    return sorted(kinds)

def field_kinds(cls):
    # the register-kind MULTISET the group models (duplicates preserved, so a
    # three-z-register group does not match a one-z form). The GPR flavors
    # (guse/gdef/grmw/abase/asrc) all map to 'g' (address bases and arithmetic
    # sources carry pointers; data uses must not -- either way they are GPR
    # operands the decoded text spells xN/wN).
    gkinds = {'guse', 'gdef', 'grmw', 'abase', 'asrc'}
    if cls.get('fields'):
        out = []
        for f in cls['fields']:
            k = f['kind']
            if k in gkinds:
                out.append('g')
            elif k == 'vs':
                out.append('v')
            else:
                out.append(k[0])
        return sorted(out)
    return ['g'] * len(fields_of(cls))

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--tables', required=True)
    ap.add_argument('--workdir', required=True)
    ap.add_argument('--fuzz', type=int, default=200000)
    ap.add_argument('--as247', default='')
    ap.add_argument('--od247', default='')
    ap.add_argument('--tmp', required=True)
    ap.add_argument('--holes-fatal', action='store_true')
    args = ap.parse_args()

    tables = json.load(open(args.tables))
    accept, groups = accept_fn(tables)
    print('tables: %d classes/groups, %d accepted words' %
          (len(tables['classes']), sum(len(c['words']) for c in tables['classes'])))

    asbins = ['as'] + ([args.as247] if args.as247 else [])
    ods = ['objdump'] + ([args.od247] if args.od247 else [])
    asver = []
    for a in asbins:
        v = subprocess.run([a, '--version'], capture_output=True, text=True).stdout.splitlines()[0]
        asver.append((a, v))
    print('assemblers: ' + '; '.join(v for _, v in asver))

    errors = 0

    # ---- 1. the battery: every accepted word + register instantiations ----
    words = []
    seen = set()
    for c in tables['classes']:
        for w in instantiate(0, c) and []:  # noqa (keep the shape obvious)
            pass
        for w in c['words']:
            for inst in instantiate(w, c):
                if inst not in seen:
                    seen.add(inst)
                    words.append(inst)
    print('battery: %d instantiated words' % len(words))
    # The NEWEST binutils is the decoding authority: the tables' enumeration
    # (like the ISA reference they came from) includes encodings that OLDER
    # assemblers predate (binutils 2.42 does not know the FMLALL forms that
    # 2.47 decodes, for instance). The battery therefore requires the newest
    # assembler to decode every accepted word and treats the older one's
    # disagreements as informational.
    failnew, decnew = run_gas(words, 'bat42', asbins[0], ods[0], args.tmp)
    decold = None
    if args.as247:
        _, decold = run_gas(words, 'bat247', args.as247, args.od247, args.tmp)
        # when the 2.47 assembler is available it is the authority
        failnew, decnew = run_gas(words, 'bat247', args.as247, args.od247, args.tmp)
    oldmiss = 0
    for w in words:
        if w in failnew:
            print('BATTERY FAIL: accepted word 0x%08x does not assemble (newest)' % w)
            errors += 1
        elif w not in decnew:
            print('BATTERY FAIL: accepted word 0x%08x does not disassemble (newest)' % w)
            errors += 1
        elif decold is not None and w not in decold:
            oldmiss += 1  # the older assembler predates this encoding: fine
    if oldmiss:
        print('battery: %d words the older assembler predates (fine)' % oldmiss)

    # ---- 2. the coverage: the openssl arm64 .inst words ----
    cov = 0
    ossl = os.path.join(args.workdir, 'projects', 'sarcastic-openssl4')
    if os.path.isdir(ossl):
        pat = re.compile(r'\.inst\s+0x([0-9a-fA-F]{8})')
        for root, dirs, files in os.walk(ossl):
            dirs[:] = [d for d in dirs if d not in ('.git',)]
            for fn in files:
                if not fn.endswith('.S'):
                    continue
                p = os.path.join(root, fn)
                try:
                    text = open(p, errors='replace').read()
                except OSError:
                    continue
                for m in pat.finditer(text):
                    w = int(m.group(1), 16)
                    cov += 1
                    g = accept(w)
                    if g is None:
                        print('COVERAGE FAIL: 0x%08x in %s is not accepted' % (w, p))
                        errors += 1
        print('coverage: %d .inst words in the openssl arm64 assembly' % cov)
    else:
        print('coverage: projects/sarcastic-openssl4 not checked out; skipped')

    # ---- 3. the fuzz ----
    rng = random.Random(0xd071267)
    # sample spaces: the SIMD/FP data-processing space (bits[28:25] 7 or 15)
    # and the SVE top bytes of the accepted groups plus their neighbors
    topbytes = set()
    for c in tables['classes']:
        topbytes.add((c['words'][0] >> 24) & 0xff)
    sve_tops = sorted(t for t in topbytes if (t & 0xf0) in (0x00, 0x20, 0x40, 0x60,
                                                            0xa0, 0xc0, 0xe0))
    words = []
    for i in range(args.fuzz):
        if i % 2 == 0:
            lo = rng.getrandbits(24)
            hi = 7 if rng.getrandbits(1) else 15
            words.append((hi << 28) | lo)
        else:
            tb = rng.choice(sve_tops) if sve_tops else rng.getrandbits(8)
            words.append((tb << 24) | rng.getrandbits(24))
    words = list(dict.fromkeys(words))
    print('fuzz: %d distinct words' % len(words))
    fail42, dec42 = run_gas(words, 'fz42', asbins[0], ods[0], args.tmp)
    dec247 = None
    if args.as247:
        _, dec247 = run_gas(words, 'fz247', args.as247, args.od247, args.tmp)
    # the newest assembler is the decoding authority (see the battery note)
    if args.as247:
        dec42, dec247 = dec247, dec42
    accepted = 0
    holes = 0
    for w in words:
        g = accept(w)
        if g is not None:
            accepted += 1
            if w in fail42 or w not in dec42:
                print('FUZZ SOUNDNESS FAIL: accepted word 0x%08x (%s) does not'
                      ' decode' % (w, g['cls']))
                errors += 1
        else:
            d = dec42.get(w)
            if d is None:
                continue  # gas rejects it: consistent with the decoder
            mnem = d.split()[0]
            if dec247 is not None and dec247.get(w, d) != d:
                continue  # the two binutils disagree: not a hole, skip
            # a hole: gas decodes it (both versions agreeing) to a mnemonic one
            # of the SVE groups claims, with the group's register-kind shape --
            # but the decoder rejects it. The mnemonic+shape match is a
            # TRIAGE heuristic, not proof of a gap: several of the modeled
            # families share their mnemonic and register shape with SIBLING
            # encoding spaces that are deliberately rejected (A64 `adr xN,
            # label` vs SVE `adr zN, [zN, zN, lsl #k]`; the SVE2.1 .q permute
            # forms vs the SVE .b/.h/.s/.d ones; the ORR wide-logical
            # immediate `mov zN, #bits` vs the DUP immediate `mov zN, #imm8`).
            # A reported hole must be triaged by hand against the ISA
            # reference: an enumeration gap (add the family to the tables) or
            # a deliberate reject (add it to the triage list below).
            # The SVE2.1 .q forms (permutes, ld/st data, ...) are deliberate
            # rejects -- except the DUP/MOV .q element/vector forms the model
            # accepts (svedupel).
            if re.search(r'\.q\b', d) and not re.match(r'^(dup|mov)\s+z\d+\.q\s*,\s*(z\d+\.q\[\d+\]|q\d+)\s*$', d):
                continue
            if mnem in ('mov', 'dup') and re.match(r'^mov\s+z\d+\.[a-z]+, #-?[0-9xa-fA-F]+', d):
                continue  # the ORR/CPY wide-immediate siblings: deliberately rejected
            if mnem.startswith(('ld', 'st')):
                # the ld/st siblings the model deliberately rejects: the
                # REGISTER-offset addressing ([xN, xM, lsl #k] -- the model
                # accepts base+immediate only, matching what the openssl SVE
                # perlasm emits), the sp base, and the negative MUL VL
                # displacement (the footprint check assumes non-negative).
                m = re.search(r'\[(.*)\]', d)
                if m:
                    parts = [p.strip() for p in m.group(1).split(',')]
                    if parts and parts[0] == 'sp':
                        continue
                    if len(parts) >= 2 and re.match(r'^[xwz]\d+', parts[1]):
                        continue
                    negs = [p for p in parts[1:]
                            if re.match(r'^#-\d+, mul vl$', p)]
                    if negs:
                        continue
            # the SVE2 SXTW/UXtw-extended ADR siblings and the SVE2p1 REVER/
            # REVW .d forms: deliberately rejected siblings of the modeled
            # adr/reverse families.
            if mnem == 'adr' and re.search(r'sxtw|uxtw', d):
                continue
            if mnem in ('revb', 'revh', 'revw', 'revd') and '/z,' in d:
                continue  # the SVE2p1 REVER-style .d forms: deliberately rejected
            kinds = decoded_reg_kinds(d)
            for c in tables['classes']:
                if not c['cls'].startswith('sve') or mnem not in (c['mnems'] or []):
                    continue
                want = field_kinds(c)
                if kinds == want:
                    print('FUZZ HOLE: 0x%08x decodes to `%s` (%s) which group'
                          ' %s claims, but the decoder rejects it: %s'
                          % (w, mnem, d, c['cls'], d))
                    holes += 1
                    break
    print('fuzz: %d accepted-and-decodable, %d holes' % (accepted, holes))
    if holes and args.holes_fatal:
        errors += holes

    if errors:
        print('VALIDATION FAILED: %d errors' % errors)
        sys.exit(1)
    print('VALIDATION PASSED')
    sys.exit(0)

if __name__ == '__main__':
    main()
