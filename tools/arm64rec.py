#!/usr/bin/env python3
"""arm64rec - static recompiler: AArch64 ELF shared object -> C.

Input : an AArch64 ELF (.so) and its llvm-objdump disassembly.
Output: C source files with one C function per guest function,
        plus a function table used by the runtime for indirect calls.

Design (N64Recomp-style):
  * every guest function F at vaddr A becomes  void f_A(Ctx *c)
  * guest registers are cached in C locals inside the function
  * intra-function branches become gotos; calls become C calls
  * guest addresses == host addresses (image mapped at rt_img_base)
"""
import re, sys, os, struct, bisect, collections

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from elfmodel import Elf

# name prefixes of generated functions; a second module (--module N) gets m<N>_f_ / m<N>_fb_
FN = 'f_'
FB = 'fb_'
MODULE = 0
FILEPFX = ''      # generated file names: rec_NNNN.c / functable.c, or m<N>_rec_NNNN.c / m<N>_functable.c

# ----------------------------------------------------------------------------------
# disassembly parsing
# ----------------------------------------------------------------------------------
LINE_RE = re.compile(r'^\s*([0-9a-f]+):\s*(?:[0-9a-f]{2} [0-9a-f]{2} [0-9a-f]{2} [0-9a-f]{2}\s*)?\t([^\t]+)(?:\t(.*))?$')

def parse_dis(path, lo=None, hi=None):
    """yield (addr, mnemonic, operand_string) from llvm-objdump -d --no-show-raw-insn output"""
    with open(path) as f:
        for line in f:
            m = LINE_RE.match(line)
            if not m: continue
            a = int(m.group(1), 16)
            if lo is not None and a < lo: continue
            if hi is not None and a >= hi: break
            mn = m.group(2).strip(); ops = (m.group(3) or '')
            i = ops.find('//')
            if i >= 0: ops = ops[:i]
            yield a, mn, ops.strip()

def split_ops(s):
    out, depth, cur = [], 0, ''
    for ch in s:
        if ch in '[{': depth += 1
        elif ch in ']}': depth -= 1
        if ch == ',' and depth == 0:
            out.append(cur.strip()); cur = ''
        else:
            cur += ch
    if cur.strip(): out.append(cur.strip())
    return out

class Unsupported(Exception):
    pass

# ----------------------------------------------------------------------------------
# operands
# ----------------------------------------------------------------------------------
GPR_RE = re.compile(r'^([xw])(\d+)$')
FPR_RE = re.compile(r'^([bhsdq])(\d+)$')
VEC_RE = re.compile(r'^v(\d+)\.(\d*)([bhsdq])$')
VEL_RE = re.compile(r'^v(\d+)\.(\d*)([bhsdq])\[(\d+)\]$')
ARR = {'16b': (8, 16), '8b': (8, 8), '8h': (16, 8), '4h': (16, 4), '4s': (32, 4), '2s': (32, 2),
       '2d': (64, 2), '1d': (64, 1), '1q': (128, 1), '2h': (16, 2), '4b': (8, 4)}
UF = {8: 'b', 16: 'h', 32: 's', 64: 'd'}       # unsigned lane field
SF = {8: 'sb', 16: 'sh', 32: 'ss', 64: 'sd'}   # signed lane field
FF = {32: 'f', 64: 'fd'}                        # float lane field
UT = {8: 'uint8_t', 16: 'uint16_t', 32: 'uint32_t', 64: 'uint64_t'}
ST = {8: 'int8_t', 16: 'int16_t', 32: 'int32_t', 64: 'int64_t'}

def imm(tok):
    t = tok.strip()
    if not t.startswith('#'): raise Unsupported('imm ' + tok)
    t = t[1:]
    try:
        return int(t, 0)
    except ValueError:
        raise Unsupported('imm ' + tok)

def fimm(tok):
    return float(tok.strip()[1:])

def is_imm(tok): return tok.strip().startswith('#')

def gpr(tok):
    """returns (name_or_None, width). name None means zero register."""
    t = tok.strip()
    if t == 'sp': return ('SP', 64)
    if t == 'wsp': return ('SP', 32)
    if t == 'xzr': return (None, 64)
    if t == 'wzr': return (None, 32)
    m = GPR_RE.match(t)
    if not m: raise Unsupported('gpr ' + tok)
    n = int(m.group(2))
    if n > 30: raise Unsupported('gpr ' + tok)
    return ('R%d' % n, 64 if m.group(1) == 'x' else 32)

def is_gpr(tok):
    t = tok.strip()
    return t in ('sp', 'wsp', 'xzr', 'wzr') or bool(GPR_RE.match(t))

def width(tok): return gpr(tok)[1]

def rd(tok):
    """read GPR as C expression of its width (uint64_t / uint32_t)"""
    name, w = gpr(tok)
    if name is None: return '0ull' if w == 64 else '0u'
    return name if w == 64 else '((uint32_t)%s)' % name

def rd64(tok):
    name, w = gpr(tok)
    if name is None: return '0ull'
    return name if w == 64 else '((uint64_t)(uint32_t)%s)' % name

def wr(tok, expr):
    name, w = gpr(tok)
    if name is None: return '(void)(%s);' % expr
    if w == 64: return '%s = (uint64_t)(%s);' % (name, expr)
    return '%s = (uint32_t)(%s);' % (name, expr)

def U(w): return 'uint64_t' if w == 64 else 'uint32_t'
def S(w): return 'int64_t' if w == 64 else 'int32_t'

def fpr(tok):
    m = FPR_RE.match(tok.strip())
    if not m: raise Unsupported('fpr ' + tok)
    return ('V%d' % int(m.group(2)), {'b': 8, 'h': 16, 's': 32, 'd': 64, 'q': 128}[m.group(1)])

def is_fpr(tok): return bool(FPR_RE.match(tok.strip()))

def vec(tok):
    m = VEC_RE.match(tok.strip())
    if not m: raise Unsupported('vec ' + tok)
    arr = m.group(2) + m.group(3)
    if arr not in ARR: raise Unsupported('arr ' + tok)
    es, n = ARR[arr]
    return ('V%d' % int(m.group(1)), es, n)

def is_vec(tok): return bool(VEC_RE.match(tok.strip()))

def vel(tok):
    m = VEL_RE.match(tok.strip())
    if not m: raise Unsupported('vel ' + tok)
    es = {'b': 8, 'h': 16, 's': 32, 'd': 64, 'q': 128}[m.group(3)]
    return ('V%d' % int(m.group(1)), es, int(m.group(4)))

def is_vel(tok): return bool(VEL_RE.match(tok.strip()))

def vlist(tok):
    t = tok.strip()
    if not (t.startswith('{') and t.endswith('}')): raise Unsupported('vlist ' + tok)
    inner = t[1:-1].strip()
    if ' - ' in inner:  # range form { v0.4s - v3.4s }
        a, b = [x.strip() for x in inner.split(' - ')]
        va, vb = vec(a), vec(b)
        na, nb = int(va[0][1:]), int(vb[0][1:])
        cnt = (nb - na) % 32 + 1
        regs = ['V%d' % ((na + i) % 32) for i in range(cnt)]
        return regs, va[1], va[2], None
    parts = [p.strip() for p in inner.split(',')]
    regs = []; es = n = None
    for p in parts:
        v = vec(p); regs.append(v[0]); es, n = v[1], v[2]
    return regs, es, n, None

def shift_op(expr, w, kind, amt):
    if amt == 0: return expr
    if kind == 'lsl': return '((%s)((%s) << %d))' % (U(w), expr, amt)
    if kind == 'lsr': return '((%s)((%s) >> %d))' % (U(w), expr, amt)
    if kind == 'asr': return '((%s)((%s)(%s) >> %d))' % (U(w), S(w), expr, amt)
    if kind == 'ror': return ('ror64(%s, %d)' if w == 64 else 'ror32(%s, %d)') % (expr, amt)
    raise Unsupported('shift ' + kind)

EXT = {'uxtb': (8, False), 'uxth': (16, False), 'uxtw': (32, False), 'uxtx': (64, False),
       'sxtb': (8, True), 'sxth': (16, True), 'sxtw': (32, True), 'sxtx': (64, True)}

def extend(regtok, kind, amt, w):
    """extended register operand (value at width w)"""
    bits, sgn = EXT[kind]
    src = rd64(regtok)
    if sgn: v = '((uint64_t)sext64(%s, %d))' % (src, bits)
    else: v = '((%s) & 0x%xull)' % (src, (1 << bits) - 1 if bits < 64 else (1 << 64) - 1)
    if amt: v = '(%s << %d)' % (v, amt)
    return '((%s)%s)' % (U(w), v)

def operand2(toks, w):
    """flexible second operand: #imm{, lsl #n} | reg{, shift #n} | reg, ext{ #n}"""
    t0 = toks[0]
    if is_imm(t0):
        v = imm(t0)
        if len(toks) > 1:
            k, a = toks[1].split()
            if k != 'lsl': raise Unsupported('imm shift')
            v = v << imm(a)
        v &= (1 << w) - 1
        return '((%s)0x%xull)' % (U(w), v)
    if len(toks) == 1:
        if width(t0) != w:
            # e.g. add x0, x1, w2 is printed with explicit extend; bare mismatch -> uxtw
            return extend(t0, 'uxtw', 0, w)
        return rd(t0)
    sp = toks[1].split()
    k = sp[0]; a = imm(sp[1]) if len(sp) > 1 else 0
    if k in EXT: return extend(t0, k, a, w)
    if width(t0) != w: raise Unsupported('width mismatch')
    return shift_op(rd(t0), w, k, a)

COND = {'eq', 'ne', 'cs', 'hs', 'cc', 'lo', 'mi', 'pl', 'vs', 'vc', 'hi', 'ls', 'ge', 'lt', 'gt', 'le', 'al', 'nv'}
def cond(c):
    c = c.strip()
    c = {'cs': 'hs', 'cc': 'lo'}.get(c, c)
    if c not in COND: raise Unsupported('cond ' + c)
    return 'C_%s(F)' % c.upper()

def label_addr(tok):
    t = tok.strip()
    i = t.find('<')
    if i >= 0: t = t[:i].strip()
    if t.startswith('#'): t = t[1:]
    return int(t, 16)

# ----------------------------------------------------------------------------------
# translator
# ----------------------------------------------------------------------------------
class FuncCtx:
    def __init__(self, tr, start, end, insns):
        self.tr = tr; self.start = start; self.end = end; self.insns = insns
        self.addrs = set(a for a, _, _ in insns)
        self.targets = set()      # intra-function goto targets
        self.uses_flags = False
        self.has_br = False
        self.br_sites = []        # addresses of this function's br instructions
        self.restricted = None    # br dispatch limited to the jump-table targets (set of addresses), or None
        self.unsupported = []

    def inside(self, a): return self.start <= a < self.end and a in self.addrs

class Translator:
    def __init__(self, elf, funcs, plt_map, entries_extra=()):
        self.elf = elf
        self.funcs = sorted(funcs)                     # list of (start, end)
        self.fstarts = set(s for s, _ in self.funcs)
        self.plt = plt_map                             # stub addr -> import name
        self.plt_local = elf.plt_local()               # stub addr -> local defined function vaddr
        self.encrypted = []                            # functions whose bytes are encrypted on disk
        # function starts known from metadata (unwind info, symbol tables), not inferred from code
        self.fde_starts = set(s_ for s_, _ in elf.fdes()) | set(elf.symtab_funcs()) | \
            set(d['value'] for d in elf.dynsyms() if d['type'] == 2 and d['shndx'] != 0)
        self.code_lo = min([s for s, _ in self.funcs] + list(plt_map) + list(self.plt_local)) if self.funcs else 0
        self.code_hi = max([e for _, e in self.funcs] + [a + 16 for a in plt_map] + [a + 16 for a in self.plt_local]) if self.funcs else 0   # PLT sits after .text
        self.extra_entries = collections.defaultdict(set)  # containing func start -> set(entry addrs)
        self.entry_owner = {}                          # entry addr -> containing func start
        starts = [s for s, _ in self.funcs]
        orphans = []
        for a in sorted(entries_extra):
            if a in self.fstarts: continue
            i = bisect.bisect_right(starts, a) - 1
            if i >= 0 and self.funcs[i][0] <= a < self.funcs[i][1]:
                self.extra_entries[self.funcs[i][0]].add(a); self.entry_owner[a] = self.funcs[i][0]
            else:
                orphans.append(a)
        # code reachable only through calls/pointers but not covered by unwind info:
        # make it a function running up to the next known start
        text_end = elf.text[1]
        for a in orphans:
            j = bisect.bisect_right(starts, a)
            e = starts[j] if j < len(starts) else text_end
            self.funcs.append((a, e))
        self.funcs.sort()
        # orphans may split each other: trim
        fx = []
        for i, (s0, e0) in enumerate(self.funcs):
            if i + 1 < len(self.funcs) and e0 > self.funcs[i + 1][0]: e0 = self.funcs[i + 1][0]
            fx.append((s0, e0))
        self.funcs = fx
        self.fstarts = set(s for s, _ in self.funcs)
        self.stats = collections.Counter()
        self.samples = collections.defaultdict(list)

    # -- call/jump target helpers --
    def resolve(self, t):
        """a function that is only `b X` (trampoline): call / jump to X directly"""
        tp = getattr(self, 'tramp', None)
        for _ in range(4):
            if not tp or t not in tp: break
            t = tp[t]
        return t
    def callee_expr(self, a):
        """C statement to call guest address a directly (or None if unknown)"""
        if a in self.plt_local:
            t = self.plt_local[a]
            if t in self.fstarts or t in self.entry_owner: return FN + '%x(c);' % t
        if a in self.plt:
            if MODULE and a in self.plt_slot:   # extra modules: call through the GOT slot the loader filled
                return 'rt_call(c, ld64(IMG(0x%x)));' % self.plt_slot[a]
            return 'IMPCALL(%s);' % self.plt[a]
        if a in self.fstarts or a in self.entry_owner: return FN + '%x(c);' % a
        return None

    def reachable(self, start, insns, roots):
        """addresses reachable by control flow from the given roots (within the function).
        Returns None if the function has an indirect jump (br): then everything is treated as reachable."""
        idx = {a: i for i, (a, _, _) in enumerate(insns)}
        seen = set(); stack = [r for r in roots if r in idx]
        while stack:
            a = stack.pop()
            if a in seen: continue
            seen.add(a)
            i = idx[a]; _, mn, ops = insns[i]
            nxt = insns[i + 1][0] if i + 1 < len(insns) else None
            falls = True
            if mn in ('br', 'braa', 'brab', 'braaz', 'brabz'): return None
            if mn in ('b', 'ret', 'retaa', 'retab', 'udf', 'hlt'): falls = False
            if mn == 'b' or mn.startswith('b.') or mn.startswith('bc.') or mn in ('cbz', 'cbnz', 'tbz', 'tbnz'):
                t = ops.split(',')[-1].strip().split(' ')[0]
                try:
                    ta = int(t, 16)
                    if ta in idx: stack.append(ta)
                except ValueError:
                    pass
            if falls and nxt is not None: stack.append(nxt)
        return seen

    def translate_function(self, start, end, insns):
        fc = FuncCtx(self, start, end, insns)
        fc.xs, fc.vs, _ = regs_used(insns)
        fc.inline_ok = bool(getattr(self, 'inl', None)) and len(insns) <= INLINE_CALLER_MAX
        if any(mn == 'bl' and EMUTLS_FAST and not MODULE and self.resolve(_bl_target(ops)) == EMUTLS_FN for _, mn, ops in insns):
            fc.xs = sorted(set(fc.xs) | {0, 30})
        if fc.inline_ok:
            # registers of every leaf this function may inline: they live in this function's host locals
            xs, vs = set(fc.xs), set(fc.vs)
            for a, mn, ops in insns:
                if mn in ('bl', 'b'):
                    try: t = label_addr(ops.split(',')[0])
                    except Exception: continue
                    if not fc.inside(t): t = self.resolve(t)
                    ins = self.inl.get(t)
                    if ins is not None and not fc.inside(t):
                        x2, v2, _ = regs_used(ins); xs |= set(x2); vs |= set(v2)
            fc.xs, fc.vs = sorted(xs), sorted(vs)
        body = []
        roots = [start] + sorted(self.extra_entries.get(start, ()))
        reach = self.reachable(start, insns, roots)
        fc.reach = reach
        for a, mn, ops in insns:
            try:
                lines = self.emit(fc, a, mn, ops)
            except (Unsupported, KeyError, IndexError, ValueError, AttributeError) as e:
                kind = 'unsupported' if isinstance(e, Unsupported) else 'decode-error(%s)' % type(e).__name__
                if reach is not None and a not in reach: kind += '-unreachable'
                else: fc.unsup_reachable = getattr(fc, 'unsup_reachable', 0) + 1
                fc.unsupported.append((a, mn, ops, str(e)))
                self.stats['%s:%s' % (kind, mn)] += 1
                if len(self.samples[mn]) < 3: self.samples[mn].append('%x: %s %s' % (a, mn, ops))
                lines = ['STORE_ALL(); rt_trap(c, IMG(0x%x), "%s %s");' % (a, mn, ops.replace('\\', '\\\\').replace('"', "'"))]
            if a in getattr(self, 'sl_sites', {}):
                # script-string text access (tools/sl_access_sites.txt): redirect node+0x14 to external text
                lines = lines + ['R%d = rt_sl_translate(R%d);' % (self.sl_sites[a], self.sl_sites[a])]
                self.sl_sites_done.add(a)
            body.append((a, lines))
        return fc, body

    # ------------------------------------------------------------------
    def emit(self, fc, a, mn, ops):
        o = split_ops(ops)
        h = getattr(self, 'i_' + mn.replace('.', '_'), None)
        if h is None:
            if mn.startswith('b.') or mn.startswith('bc.'):
                return self.cond_branch(fc, a, mn.split('.', 1)[1], o)
            h = GENERIC.get(mn)
            if h is None: raise Unsupported(mn)
            return h(self, fc, a, mn, o)
        return h(fc, a, o)

    # ---------- control flow ----------
    def jump(self, fc, a, target, tail=True):
        """unconditional transfer to target (goto inside, tail call outside)"""
        if fc.inside(target):
            fc.targets.add(target); return ['goto L_%x;' % target]
        call = self.callee_expr(target)
        if call: return ['STORE_ALL(); %s return;' % call]
        return ['STORE_ALL(); rt_call(c, IMG(0x%x)); return;' % target]

    def i_b(self, fc, a, o):
        t = label_addr(o[0])
        if not fc.inside(t): t = self.resolve(t)
        if not fc.inside(t):
            r = self.inline_leaf(fc, a, t, tail=True)
            if r is not None: return r
        return self.jump(fc, a, t)

    # ---- tiny leaf inlining ----
    # tr.inl: function start -> instructions of a leaf small enough to copy into its callers (see leaf_inlineable).
    # A bl to one becomes the leaf's own code on the caller's host locals: no register write-back, call or reload.
    # Its internal labels get a per-site prefix, and ret becomes a jump past the copy (a tail jump keeps its return).
    def inline_leaf(self, fc, a, t, tail=False):
        inl = getattr(self, 'inl', None)
        if not inl or not getattr(fc, 'inline_ok', False): return None
        ins = inl.get(t)
        if ins is None: return None
        sub = FuncCtx(self, t, ins[-1][0] + 4, ins)
        sub.xs, sub.vs = fc.xs, fc.vs
        tag = 'I%x' % a
        code = []
        try:
            for ca, mn, ops in ins:
                if mn in ('ret', 'retaa', 'retab'):
                    lines = ['STORE_ALL(); return;'] if tail else ['goto %s_e;' % tag]
                else:
                    lines = self.emit(sub, ca, mn, ops)
                code.append((ca, lines))
        except Exception:
            self.stats['info:inline-failed'] += 1
            return None
        if sub.has_br or sub.unsupported: return None
        lab = re.compile(r'goto L_([0-9a-f]+);')
        def fix(m):
            x = int(m.group(1), 16)
            if x not in sub.targets: raise ValueError('inline: foreign label')
            return 'goto %s_%x;' % (tag, x)
        mns = {ca: mn for ca, mn, _ in ins}
        for ca, lines in code:
            for l in lines:
                if mns.get(ca) == 'bl' and t in getattr(self, 'inl_nonleaf', ()):
                    # a call of a non-leaf copy: must be a reduced (call-set) call or an inlined leaf, nothing else
                    if 'STORE_ALL' in l or 'LOAD_ALL' in l or 'rt_call' in l or 'IMPCALL' in l or 'return' in l.replace('RT_UNWIND_CHECK', ''):
                        self.stats['info:inline-rejected'] += 1
                        return None
                    continue
                if (l != 'STORE_ALL(); return;' and 'return' in l) or 'STORE_ALL' in l and l != 'STORE_ALL(); return;' or 'LOAD_ALL' in l or 'rt_call' in l or 'IMPCALL' in l or _CALLED_RE.search(l):
                    self.stats['info:inline-rejected'] += 1
                    return None
        out = [] if tail else ['R30 = IMG(0x%x);' % (a + 4)]
        try:
            for ca, lines in code:
                if ca in sub.targets: out.append('%s_%x: ;' % (tag, ca))
                out.extend(lab.sub(fix, l) for l in lines)
        except ValueError:
            self.stats['info:inline-failed'] += 1
            return None
        if not tail: out.append('%s_e: ;' % tag)
        if sub.uses_flags: fc.uses_flags = True
        self.stats['info:inlined-%s%s' % ('tail' if tail else 'calls', '-nonleaf' if t in getattr(self, 'inl_nonleaf', ()) else '')] += 1
        return out

    def cond_branch(self, fc, a, cc, o):
        fc.uses_flags = True
        j = self.jump(fc, a, label_addr(o[0]))
        return ['if (%s) { %s }' % (cond(cc), ' '.join(j))]

    def i_cbz(self, fc, a, o):
        return ['if (%s == 0) { %s }' % (rd(o[0]), ' '.join(self.jump(fc, a, label_addr(o[1]))))]
    def i_cbnz(self, fc, a, o):
        return ['if (%s != 0) { %s }' % (rd(o[0]), ' '.join(self.jump(fc, a, label_addr(o[1]))))]
    def i_tbz(self, fc, a, o):
        return ['if (((%s >> %d) & 1) == 0) { %s }' % (rd64(o[0]), imm(o[1]), ' '.join(self.jump(fc, a, label_addr(o[2]))))]
    def i_tbnz(self, fc, a, o):
        return ['if (((%s >> %d) & 1) != 0) { %s }' % (rd64(o[0]), imm(o[1]), ' '.join(self.jump(fc, a, label_addr(o[2]))))]

    def i_bl(self, fc, a, o):
        t = self.resolve(label_addr(o[0]))
        if t == EMUTLS_FN and not MODULE and EMUTLS_FAST:
            # __emutls_get_address (compiler runtime, AArch64 ABI): x0 in, x0 out, nothing else to sync
            self.stats['info:emutls-fast'] += 1
            return ['c->sp = SP; R30 = IMG(0x%x); R0 = rt_emutls(c, R0);' % (a + 4)]
        if self.plt.get(t) in ('setjmp', '_setjmp', 'sigsetjmp'):
            # inline host setjmp: this C frame is the one a later longjmp returns into
            return ['R30 = IMG(0x%x); STORE_ALL(); { RtJmp *j_ = rt_setjmp_prepare(c, c->x[0]); '
                    'if (RT_SETJMP(j_->hb) == 0) { c->x[0] = 0; } else { rt_setjmp_resume(c, j_); } } LOAD_ALL();' % (a + 4)]
        r = self.inline_leaf(fc, a, t)
        if r is not None: return r
        call = self.callee_expr(t) or 'rt_call(c, IMG(0x%x));' % t
        cs = self.call_set(t)
        if cs is not None and not MODULE:
            return [self.reduced_call(fc, a, call, cs)]
        # After a normal return the guest sp is what it was at the call (AAPCS64). If it is not, the callee did a
        # non-local unwind in guest code (LuaJIT's lj_vm_unwind_c / lj_vm_unwind_ff reset sp to an outer C frame and
        # return from / continue in that frame): this host frame is dead, so leave it without touching the state.
        # The host frame whose sp matches is the one the guest returned into, and it simply continues.
        # (libgame only: the protector modules are left exactly as they were.)
        return ['R30 = IMG(0x%x); STORE_ALL(); %s %sLOAD_ALL();' % (a + 4, call, '' if MODULE else 'RT_UNWIND_CHECK(); ')]

    # ---- reduced register sync at direct calls (call sets) ----
    # tr.callsum (from callset_closure): function start -> bit mask of the registers the function and everything it
    # can reach by direct calls/jumps mention (x0..x30 = bits 0..30, v0..v31 = bits 32..63), or -1 when that closure
    # contains anything that could touch any register (indirect call/jump, syscall, hook, unknown or non-leaf import).
    # A function that never mentions a register can neither read nor change it, so a direct call only has to write
    # back the caller's registers in that set and reload the same ones afterwards; everything else stays in host locals.
    def call_set(self, t):
        cs = getattr(self, 'callsum', None)
        if cs is None: return None
        if t in self.plt: return None                      # imports keep the full sync at the call site itself
        k = t if t in self.fstarts else self.entry_owner.get(t)
        if k is None: return None
        m = cs.get(k, -1)
        return None if m == -1 else m

    def reduced_call(self, fc, a, call, m):
        xs = [n for n in fc.xs if (m >> n) & 1 or n in (29, 30)]
        vs = [n for n in fc.vs if (m >> (32 + n)) & 1]
        verify = getattr(self, 'verify_callsets', False)
        if verify: st = 'STORE_ALL();'
        elif WRITTEN_ONLY: st = '@@ST%s|%s@@ SAVE_F();' % (','.join(map(str, xs)), ','.join(map(str, vs)))   # emit_function keeps the written ones
        else: st = ' '.join(['c->x[%d] = R%d;' % (n, n) for n in xs] + ['c->sp = SP;'] + ['c->v[%d] = V%d;' % (n, n) for n in vs] + ['SAVE_F();'])
        ldx = [n for n in fc.xs if (m >> n) & 1]
        ld = ' '.join(['R%d = c->x[%d];' % (n, n) for n in ldx] + ['V%d = c->v[%d];' % (n, n) for n in vs] + ['LOAD_F();'])
        chk = ''
        if verify:
            chk = ' '.join(['if (c->x[%d] != R%d) rt_callset_bad(c, IMG(0x%x), %d);' % (n, n, a, n) for n in fc.xs if n not in ldx] +
                           ['if (c->v[%d].d[0] != V%d.d[0] || c->v[%d].d[1] != V%d.d[1]) rt_callset_bad(c, IMG(0x%x), %d);' % (n, n, n, n, a, 32 + n)
                            for n in fc.vs if n not in vs]) + ' '
        self.stats['info:calls-reduced-sync'] += 1
        if verify: ld = 'LOAD_ALL();'      # verify mode reports wrong sets and carries on with the full reload
        return 'R30 = IMG(0x%x); %s %s RT_UNWIND_CHECK(); %s%s' % (a + 4, st, call, chk, ld)

    def i_blr(self, fc, a, o):
        return ['{ uint64_t t_ = %s; R30 = IMG(0x%x); STORE_ALL(); rt_call(c, t_); %sLOAD_ALL(); }' % (rd(o[0]), a + 4, '' if MODULE else 'RT_UNWIND_CHECK(); ')]

    def i_br(self, fc, a, o):
        fc.has_br = True; fc.br_sites.append(a)
        return ['{ uint64_t t_ = %s; IJUMP(t_, 0x%x); }' % (rd(o[0]), a)]

    def i_ret(self, fc, a, o): return ['STORE_ALL(); return;']
    i_retaa = i_ret; i_retab = i_ret

    def i_braa(self, fc, a, o): return self.i_br(fc, a, o[:1])
    def i_blraa(self, fc, a, o): return self.i_blr(fc, a, o[:1])

    # ---------- system / hints ----------
    def nop(self, fc, a, o): return []
    i_nop = i_bti = i_paciasp = i_autiasp = i_pacibsp = i_autibsp = i_yield = i_hint = nop
    i_paciaz = i_autiaz = i_pacia1716 = i_autia1716 = i_autib1716 = i_xpaclri = nop
    i_prfm = i_prfum = i_csdb = i_esb = i_sb = i_isb = nop
    i_wfe = i_wfi = i_sev = i_sevl = nop
    def i_dmb(self, fc, a, o): return ['FENCE();']
    i_dsb = i_dmb
    def i_clrex(self, fc, a, o): return ['c->mon_valid = 0;']
    def i_mrs(self, fc, a, o):
        reg = o[1].strip().upper()
        if reg == 'TPIDR_EL0': return [wr(o[0], 'c->tpidr')]
        if reg == 'NZCV': fc.uses_flags = True; return [wr(o[0], '((uint64_t)flags_pack(F) << 28)')]
        return [wr(o[0], 'rt_mrs(c, "%s")' % reg)]
    def i_msr(self, fc, a, o):
        reg = o[0].strip().upper()
        if reg == 'TPIDR_EL0': return ['c->tpidr = %s;' % rd64(o[1])]
        if reg == 'NZCV': fc.uses_flags = True; return ['F = flags_unpack((uint32_t)(%s >> 28));' % rd64(o[1])]
        if not is_gpr(o[1]): raise Unsupported('msr imm')
        return ['rt_msr(c, "%s", %s);' % (reg, rd64(o[1]))]
    def i_svc(self, fc, a, o): return ['STORE_ALL(); rt_svc(c, IMG(0x%x)); LOAD_ALL();' % a]
    def i_brk(self, fc, a, o): return ['STORE_ALL(); rt_brk(c, IMG(0x%x), %d);' % (a, imm(o[0]))]
    def i_udf(self, fc, a, o): return ['STORE_ALL(); rt_trap(c, IMG(0x%x), "udf");' % a]
    i_hlt = i_brk

    # ---------- moves ----------
    def i_mov(self, fc, a, o):
        d, s = o[0], o[1]
        if is_gpr(d):
            if is_imm(s):
                w = width(d); return [wr(d, '0x%xull' % (imm(s) & ((1 << w) - 1)))]
            if is_gpr(s): return [wr(d, rd(s))]
            if is_vel(s):  # umov alias
                v, es, i = vel(s); return [wr(d, '%s.%s[%d]' % (v, UF[es], i))]
            raise Unsupported('mov ' + s)
        if is_vec(d) and is_vec(s):
            vd, es, n = vec(d); vs = vec(s)[0]
            return ['%s = %s;' % (vd, vs if es * n == 128 else 'vlo(%s)' % vs)]
        if is_vel(d):
            vd, es, i = vel(d)
            if is_gpr(s): return ['%s.%s[%d] = (%s)%s;' % (vd, UF[es], i, UT[es], rd64(s))]
            if is_vel(s):
                vs, es2, j = vel(s); return ['%s.%s[%d] = %s.%s[%d];' % (vd, UF[es], i, vs, UF[es2], j)]
        if is_fpr(d) and is_vel(s):  # dup scalar
            vd, w = fpr(d); vs, es, i = vel(s)
            return ['{ V128 t_ = vzero(); t_.%s[0] = %s.%s[%d]; %s = t_; }' % (UF[es], vs, UF[es], i, vd)]
        raise Unsupported('mov ' + ops_str(o))

    def i_movz(self, fc, a, o):
        v = imm(o[1])
        if len(o) > 2: v <<= imm(o[2].split()[1])
        w = width(o[0]); return [wr(o[0], '0x%xull' % (v & ((1 << w) - 1)))]
    def i_movn(self, fc, a, o):
        v = imm(o[1])
        if len(o) > 2: v <<= imm(o[2].split()[1])
        w = width(o[0]); return [wr(o[0], '0x%xull' % (~v & ((1 << w) - 1)))]
    def i_movk(self, fc, a, o):
        v = imm(o[1]); sh = imm(o[2].split()[1]) if len(o) > 2 else 0
        w = width(o[0])
        m = (0xffff << sh) & ((1 << w) - 1)
        return [wr(o[0], '(%s & 0x%xull) | 0x%xull' % (rd(o[0]), ((1 << w) - 1) & ~m, (v << sh) & m))]

    def i_adr(self, fc, a, o): return [wr(o[0], 'IMG(0x%x)' % label_addr(o[1]))]
    def i_adrp(self, fc, a, o): return [wr(o[0], 'IMG(0x%x)' % label_addr(o[1]))]

    # ---------- arithmetic ----------
    def _addsub(self, fc, o, sub, setf, carry=False):
        d = o[0]; n = o[1]
        w = width(d)
        b = operand2(o[2:], w)
        an = rd(n)
        if setf: fc.uses_flags = True
        if carry:
            fc.uses_flags = True
            cin = 'F.c'
        else:
            cin = '1' if sub else '0'
        bb = '(%s)~%s' % (U(w), b) if sub else b
        if setf:
            return [wr(d, 'awc%d(%s, %s, %s, &F)' % (w, an, bb, cin))]
        return [wr(d, '(%s)(%s + %s + %s)' % (U(w), an, bb, cin))]

    def i_add(self, fc, a, o):
        if is_vec(o[0]): return vec_bin(self, fc, a, 'add', o)
        if is_fpr(o[0]): return scalar_int_bin(o, '+')
        return self._addsub(fc, o, False, False)
    def i_adds(self, fc, a, o): return self._addsub(fc, o, False, True)
    def i_sub(self, fc, a, o):
        if is_vec(o[0]): return vec_bin(self, fc, a, 'sub', o)
        if is_fpr(o[0]): return scalar_int_bin(o, '-')
        return self._addsub(fc, o, True, False)
    def i_subs(self, fc, a, o): return self._addsub(fc, o, True, True)
    def i_adc(self, fc, a, o): return self._addsub(fc, o, False, False, carry=True)
    def i_adcs(self, fc, a, o): return self._addsub(fc, o, False, True, carry=True)
    def i_sbc(self, fc, a, o): return self._addsub(fc, o, True, False, carry=True)
    def i_sbcs(self, fc, a, o): return self._addsub(fc, o, True, True, carry=True)
    def i_cmp(self, fc, a, o): return self._addsub(fc, [zr_of(o[0])] + o, True, True)
    def i_cmn(self, fc, a, o): return self._addsub(fc, [zr_of(o[0])] + o, False, True)
    def i_neg(self, fc, a, o):
        if is_vec(o[0]): return vec_un(self, fc, a, 'neg', o)
        if is_fpr(o[0]):
            vd, w = fpr(o[0]); vs, _ = fpr(o[1]); return ['%s = vU64((uint64_t)(-(int64_t)%s.d[0]));' % (vd, vs)]
        return self._addsub(fc, [o[0], zr_of(o[0])] + o[1:], True, False)
    def i_negs(self, fc, a, o): return self._addsub(fc, [o[0], zr_of(o[0])] + o[1:], True, True)
    def i_ngc(self, fc, a, o): return self._addsub(fc, [o[0], zr_of(o[0])] + o[1:], True, False, carry=True)
    def i_ngcs(self, fc, a, o): return self._addsub(fc, [o[0], zr_of(o[0])] + o[1:], True, True, carry=True)

    # ---------- logical ----------
    def _logic(self, fc, o, op, inv=False, setf=False):
        d = o[0]; w = width(d)
        b = operand2(o[2:], w)
        if inv: b = '((%s)~%s)' % (U(w), b)
        e = '(%s)(%s %s %s)' % (U(w), rd(o[1]), op, b)
        if setf:
            fc.uses_flags = True
            return ['{ %s t_ = %s; nz%d(t_, &F); %s }' % (U(w), e, w, wr(d, 't_'))]
        return [wr(d, e)]
    def i_and(self, fc, a, o):
        if is_vec(o[0]): return vec_logic(o, '&')
        return self._logic(fc, o, '&')
    def i_ands(self, fc, a, o): return self._logic(fc, o, '&', setf=True)
    def i_orr(self, fc, a, o):
        if is_vec(o[0]): return vec_logic(o, '|')
        return self._logic(fc, o, '|')
    def i_eor(self, fc, a, o):
        if is_vec(o[0]): return vec_logic(o, '^')
        return self._logic(fc, o, '^')
    def i_bic(self, fc, a, o):
        if is_vec(o[0]): return vec_logic(o, '&', inv=True)
        return self._logic(fc, o, '&', inv=True)
    def i_bics(self, fc, a, o): return self._logic(fc, o, '&', inv=True, setf=True)
    def i_orn(self, fc, a, o):
        if is_vec(o[0]): return vec_logic(o, '|', inv=True)
        return self._logic(fc, o, '|', inv=True)
    def i_eon(self, fc, a, o): return self._logic(fc, o, '^', inv=True)
    def i_tst(self, fc, a, o): return self._logic(fc, [zr_of(o[0])] + o, '&', setf=True)
    def i_mvn(self, fc, a, o):
        if is_vec(o[0]): return vec_un(self, fc, a, 'not', o)
        w = width(o[0]); return [wr(o[0], '(%s)~%s' % (U(w), operand2(o[1:], w)))]

    # ---------- shifts ----------
    def _shift(self, fc, o, kind):
        d = o[0]; w = width(d); n = rd(o[1])
        if is_imm(o[2]): return [wr(d, shift_op(n, w, kind, imm(o[2]) % w))]
        amt = '(unsigned)(%s & %d)' % (rd64(o[2]), w - 1)
        if kind == 'lsl': e = '(%s)(%s << %s)' % (U(w), n, amt)
        elif kind == 'lsr': e = '(%s)(%s >> %s)' % (U(w), n, amt)
        elif kind == 'asr': e = '(%s)((%s)%s >> %s)' % (U(w), S(w), n, amt)
        else: e = 'ror%d(%s, %s)' % (w, n, amt)
        return [wr(d, e)]
    def i_lsl(self, fc, a, o): return self._shift(fc, o, 'lsl')
    def i_lsr(self, fc, a, o): return self._shift(fc, o, 'lsr')
    def i_asr(self, fc, a, o): return self._shift(fc, o, 'asr')
    def i_ror(self, fc, a, o): return self._shift(fc, o, 'ror')
    i_lslv = i_lsl; i_lsrv = i_lsr; i_asrv = i_asr; i_rorv = i_ror

    # ---------- bitfield ----------
    def i_ubfx(self, fc, a, o):
        w = width(o[0]); l, wd = imm(o[2]), imm(o[3])
        return [wr(o[0], '(%s)((%s >> %d) & 0x%xull)' % (U(w), rd64(o[1]), l, (1 << wd) - 1))]
    def i_sbfx(self, fc, a, o):
        w = width(o[0]); l, wd = imm(o[2]), imm(o[3])
        return [wr(o[0], '(%s)sext64(%s >> %d, %d)' % (U(w), rd64(o[1]), l, wd))]
    def i_ubfiz(self, fc, a, o):
        w = width(o[0]); l, wd = imm(o[2]), imm(o[3])
        return [wr(o[0], '(%s)((%s & 0x%xull) << %d)' % (U(w), rd64(o[1]), (1 << wd) - 1, l))]
    def i_sbfiz(self, fc, a, o):
        w = width(o[0]); l, wd = imm(o[2]), imm(o[3])
        return [wr(o[0], '(%s)((uint64_t)sext64(%s & 0x%xull, %d) << %d)' % (U(w), rd64(o[1]), (1 << wd) - 1, wd, l))]
    def i_bfi(self, fc, a, o):
        w = width(o[0]); l, wd = imm(o[2]), imm(o[3])
        return [wr(o[0], '(%s)bfins(%s, %s, %d, %d)' % (U(w), rd64(o[0]), rd64(o[1]), l, wd))]
    def i_bfxil(self, fc, a, o):
        w = width(o[0]); l, wd = imm(o[2]), imm(o[3])
        return [wr(o[0], '(%s)bfins(%s, %s >> %d, 0, %d)' % (U(w), rd64(o[0]), rd64(o[1]), l, wd))]
    def i_bfc(self, fc, a, o):
        w = width(o[0]); l, wd = imm(o[1]), imm(o[2])
        return [wr(o[0], '(%s)bfins(%s, 0, %d, %d)' % (U(w), rd64(o[0]), l, wd))]
    def _ext(self, o, bits, sgn):
        w = width(o[0]); s = rd64(o[1])
        if sgn: return [wr(o[0], '(%s)sext64(%s, %d)' % (U(w), s, bits))]
        return [wr(o[0], '(%s)(%s & 0x%xull)' % (U(w), s, (1 << bits) - 1))]
    def i_uxtb(self, fc, a, o): return self._ext(o, 8, False)
    def i_uxth(self, fc, a, o): return self._ext(o, 16, False)
    def i_sxtb(self, fc, a, o): return self._ext(o, 8, True)
    def i_sxth(self, fc, a, o): return self._ext(o, 16, True)
    def i_sxtw(self, fc, a, o): return self._ext(o, 32, True)
    def i_extr(self, fc, a, o):
        if is_vec(o[0]): raise Unsupported('extr vec')
        w = width(o[0]); l = imm(o[3])
        if l == 0: return [wr(o[0], rd(o[2]))]
        return [wr(o[0], '(%s)((%s >> %d) | (%s << %d))' % (U(w), rd(o[2]), l, rd(o[1]), w - l))]

    # ---------- multiply / divide ----------
    def i_mul(self, fc, a, o):
        if is_vec(o[0]): return vec_bin(self, fc, a, 'mul', o)
        w = width(o[0]); return [wr(o[0], '(%s)(%s * %s)' % (U(w), rd(o[1]), rd(o[2])))]
    def i_madd(self, fc, a, o):
        w = width(o[0]); return [wr(o[0], '(%s)(%s + %s * %s)' % (U(w), rd(o[3]), rd(o[1]), rd(o[2])))]
    def i_msub(self, fc, a, o):
        w = width(o[0]); return [wr(o[0], '(%s)(%s - %s * %s)' % (U(w), rd(o[3]), rd(o[1]), rd(o[2])))]
    def i_mneg(self, fc, a, o):
        w = width(o[0]); return [wr(o[0], '(%s)(0 - %s * %s)' % (U(w), rd(o[1]), rd(o[2])))]
    def i_smull(self, fc, a, o):
        if is_vec(o[0]): return vec_widen(self, fc, a, 'smull', o)
        return [wr(o[0], '(uint64_t)((int64_t)(int32_t)%s * (int64_t)(int32_t)%s)' % (rd(o[1]), rd(o[2])))]
    def i_umull(self, fc, a, o):
        if is_vec(o[0]): return vec_widen(self, fc, a, 'umull', o)
        return [wr(o[0], '(uint64_t)%s * (uint64_t)%s' % (rd(o[1]), rd(o[2])))]
    def i_smaddl(self, fc, a, o):
        return [wr(o[0], '%s + (uint64_t)((int64_t)(int32_t)%s * (int64_t)(int32_t)%s)' % (rd(o[3]), rd(o[1]), rd(o[2])))]
    def i_umaddl(self, fc, a, o):
        return [wr(o[0], '%s + (uint64_t)%s * (uint64_t)%s' % (rd(o[3]), rd(o[1]), rd(o[2])))]
    def i_smsubl(self, fc, a, o):
        return [wr(o[0], '%s - (uint64_t)((int64_t)(int32_t)%s * (int64_t)(int32_t)%s)' % (rd(o[3]), rd(o[1]), rd(o[2])))]
    def i_umsubl(self, fc, a, o):
        return [wr(o[0], '%s - (uint64_t)%s * (uint64_t)%s' % (rd(o[3]), rd(o[1]), rd(o[2])))]
    def i_smnegl(self, fc, a, o):
        return [wr(o[0], '0 - (uint64_t)((int64_t)(int32_t)%s * (int64_t)(int32_t)%s)' % (rd(o[1]), rd(o[2])))]
    def i_umnegl(self, fc, a, o):
        return [wr(o[0], '0 - (uint64_t)%s * (uint64_t)%s' % (rd(o[1]), rd(o[2])))]
    def i_umulh(self, fc, a, o): return [wr(o[0], 'umulh64(%s, %s)' % (rd(o[1]), rd(o[2])))]
    def i_smulh(self, fc, a, o): return [wr(o[0], 'smulh64((int64_t)%s, (int64_t)%s)' % (rd(o[1]), rd(o[2])))]
    def i_udiv(self, fc, a, o):
        w = width(o[0]); return [wr(o[0], 'udiv%d(%s, %s)' % (w, rd(o[1]), rd(o[2])))]
    def i_sdiv(self, fc, a, o):
        w = width(o[0]); return [wr(o[0], '(%s)sdiv%d((%s)%s, (%s)%s)' % (U(w), w, S(w), rd(o[1]), S(w), rd(o[2])))]

    # ---------- bit ops ----------
    def i_clz(self, fc, a, o):
        if is_vec(o[0]): return vec_un(self, fc, a, 'clz', o)
        w = width(o[0]); return [wr(o[0], 'clz%d(%s)' % (w, rd(o[1])))]
    def i_cls(self, fc, a, o):
        if is_vec(o[0]): return vec_un(self, fc, a, 'cls', o)
        w = width(o[0]); return [wr(o[0], 'cls%d(%s)' % (w, rd(o[1])))]
    def i_rbit(self, fc, a, o):
        if is_vec(o[0]): return vec_un(self, fc, a, 'rbit', o)
        w = width(o[0]); return [wr(o[0], 'rbit%d(%s)' % (w, rd(o[1])))]
    def i_rev(self, fc, a, o):
        w = width(o[0]); return [wr(o[0], '__builtin_bswap%d(%s)' % (w, rd(o[1])))]
    def i_rev16(self, fc, a, o):
        if is_vec(o[0]): return vec_rev(o, 16)
        w = width(o[0]); return [wr(o[0], 'rev16_%d(%s)' % (w, rd(o[1])))]
    def i_rev32(self, fc, a, o):
        if is_vec(o[0]): return vec_rev(o, 32)
        return [wr(o[0], 'rev32_64(%s)' % rd(o[1]))]
    def i_rev64(self, fc, a, o):
        if is_vec(o[0]): return vec_rev(o, 64)
        return [wr(o[0], '__builtin_bswap64(%s)' % rd(o[1]))]

    # ---------- conditional ----------
    def i_csel(self, fc, a, o):
        fc.uses_flags = True
        return [wr(o[0], '%s ? %s : %s' % (cond(o[3]), rd(o[1]), rd(o[2])))]
    def i_csinc(self, fc, a, o):
        fc.uses_flags = True; w = width(o[0])
        return [wr(o[0], '%s ? %s : (%s)(%s + 1)' % (cond(o[3]), rd(o[1]), U(w), rd(o[2])))]
    def i_csinv(self, fc, a, o):
        fc.uses_flags = True; w = width(o[0])
        return [wr(o[0], '%s ? %s : (%s)~%s' % (cond(o[3]), rd(o[1]), U(w), rd(o[2])))]
    def i_csneg(self, fc, a, o):
        fc.uses_flags = True; w = width(o[0])
        return [wr(o[0], '%s ? %s : (%s)(0 - %s)' % (cond(o[3]), rd(o[1]), U(w), rd(o[2])))]
    def i_cset(self, fc, a, o):
        fc.uses_flags = True; return [wr(o[0], '%s ? 1 : 0' % cond(o[1]))]
    def i_csetm(self, fc, a, o):
        fc.uses_flags = True; w = width(o[0]); return [wr(o[0], '%s ? (%s)~0ull : 0' % (cond(o[1]), U(w)))]
    def i_cinc(self, fc, a, o):
        fc.uses_flags = True; w = width(o[0]); return [wr(o[0], '%s ? (%s)(%s + 1) : %s' % (cond(o[2]), U(w), rd(o[1]), rd(o[1])))]
    def i_cinv(self, fc, a, o):
        fc.uses_flags = True; w = width(o[0]); return [wr(o[0], '%s ? (%s)~%s : %s' % (cond(o[2]), U(w), rd(o[1]), rd(o[1])))]
    def i_cneg(self, fc, a, o):
        fc.uses_flags = True; w = width(o[0]); return [wr(o[0], '%s ? (%s)(0 - %s) : %s' % (cond(o[2]), U(w), rd(o[1]), rd(o[1])))]
    def _ccmp(self, fc, o, sub):
        fc.uses_flags = True
        w = width(o[0]); n = rd(o[0])
        b = '((%s)0x%xull)' % (U(w), imm(o[1])) if is_imm(o[1]) else rd(o[1])
        nzcv = imm(o[2])
        bb = '(%s)~%s' % (U(w), b) if sub else b
        return ['if (%s) { (void)awc%d(%s, %s, %d, &F); } else { F = flags_unpack(%d); }' % (cond(o[3]), w, n, bb, 1 if sub else 0, nzcv)]
    def i_ccmp(self, fc, a, o): return self._ccmp(fc, o, True)
    def i_ccmn(self, fc, a, o): return self._ccmp(fc, o, False)

    # ---------- loads / stores ----------
    def addr(self, o, idx):
        """parse memory operand starting at o[idx]; returns (addr_expr, writeback_stmt, n_tokens)"""
        t = o[idx].strip()
        pre = t.endswith('!')
        if pre: t = t[:-1]
        if not (t.startswith('[') and t.endswith(']')):
            # literal
            return ('IMG(0x%x)' % label_addr(t), '', 1)
        parts = [p.strip() for p in t[1:-1].split(',')]
        base = rd64(parts[0]); basetok = parts[0]
        off = '0'
        if len(parts) >= 2:
            if is_imm(parts[1]):
                off = '(uint64_t)(int64_t)%d' % imm(parts[1])
                if len(parts) > 2:  # e.g. [x0, #1, mul vl] (SVE)
                    raise Unsupported('addr ' + t)
            else:
                r = parts[1]
                if len(parts) == 3:
                    sp = parts[2].split(); k = sp[0]; amt = imm(sp[1]) if len(sp) > 1 else 0
                    if k == 'lsl': off = '(%s << %d)' % (rd64(r), amt)
                    elif k in EXT: off = extend(r, k, amt, 64)
                    else: raise Unsupported('addr ' + t)
                else:
                    off = rd64(r)
        post = len(o) > idx + 1 and is_imm(o[idx + 1]) and not pre
        postreg = len(o) > idx + 1 and is_gpr(o[idx + 1]) and not pre and o[idx + 1].strip() != ''
        if pre:
            return ('(%s + %s)' % (base, off), '%s' % wr(basetok, 'ea_'), 1)
        if post:
            return (base, wr(basetok, '%s + (uint64_t)(int64_t)%d' % (base, imm(o[idx + 1]))), 2)
        if postreg:  # ld1 {..}, [x0], x1
            return (base, wr(basetok, '%s + %s' % (base, rd64(o[idx + 1]))), 2)
        return ('(%s + %s)' % (base, off) if off != '0' else base, '', 1)

    def _ld(self, fc, a, o, size, sgn=False):
        d = o[0]
        ea, wb, _ = self.addr(o, 1)
        if is_gpr(d):
            w = width(d)
            if size == 8 * 8 and w == 64: v = 'ld64(ea_)'
            elif sgn: v = '(%s)(%s)lds%d(ea_)' % (U(w), S(w), size)
            else: v = 'ld%d(ea_)' % size
            st = wr(d, v)
        else:
            vd, fw = fpr(d)
            st = {8: '%s = vU8(ld8(ea_));', 16: '%s = vU16(ld16(ea_));', 32: '%s = vU32(ld32(ea_));',
                  64: '%s = vU64(ld64(ea_));', 128: '%s = ld128(ea_);'}[fw] % vd
        return ['{ uint64_t ea_ = %s; %s %s }' % (ea, st, wb)]

    def _st(self, fc, a, o, size):
        s = o[0]
        ea, wb, _ = self.addr(o, 1)
        if is_gpr(s):
            v = rd64(s)
            st = 'st%d(ea_, (%s)%s);' % (size, UT[size], v)
        else:
            vs, fw = fpr(s)
            st = {8: 'st8(ea_, %s.b[0]);', 16: 'st16(ea_, %s.h[0]);', 32: 'st32(ea_, %s.s[0]);',
                  64: 'st64(ea_, %s.d[0]);', 128: 'st128(ea_, %s);'}[fw] % vs
        return ['{ uint64_t ea_ = %s; %s %s }' % (ea, st, wb)]

    def _regsize(self, tok):
        if is_gpr(tok): return width(tok)
        return fpr(tok)[1]

    def i_ldr(self, fc, a, o): return self._ld(fc, a, o, self._regsize(o[0]))
    def i_str(self, fc, a, o): return self._st(fc, a, o, self._regsize(o[0]))
    i_ldur = i_ldr; i_stur = i_str; i_ldtr = i_ldr; i_sttr = i_str
    def i_ldrb(self, fc, a, o): return self._ld(fc, a, o, 8)
    def i_ldrh(self, fc, a, o): return self._ld(fc, a, o, 16)
    def i_ldrsb(self, fc, a, o): return self._ld(fc, a, o, 8, True)
    def i_ldrsh(self, fc, a, o): return self._ld(fc, a, o, 16, True)
    def i_ldrsw(self, fc, a, o): return self._ld(fc, a, o, 32, True)
    def i_strb(self, fc, a, o): return self._st(fc, a, o, 8)
    def i_strh(self, fc, a, o): return self._st(fc, a, o, 16)
    i_ldurb = i_ldrb; i_ldurh = i_ldrh; i_ldursb = i_ldrsb; i_ldursh = i_ldrsh; i_ldursw = i_ldrsw
    i_sturb = i_strb; i_sturh = i_strh
    i_ldtrb = i_ldrb; i_ldtrh = i_ldrh; i_ldtrsb = i_ldrsb; i_ldtrsh = i_ldrsh; i_ldtrsw = i_ldrsw
    i_sttrb = i_strb; i_sttrh = i_strh

    def _ldp(self, fc, a, o, sgn=False):
        ea, wb, _ = self.addr(o, 2)
        sz = self._regsize(o[0]); step = (32 if sgn else sz) // 8
        def one(tok, off):
            if is_gpr(tok):
                w = width(tok)
                if sgn: return wr(tok, '(uint64_t)(int64_t)lds32(ea_ + %d)' % off)
                return wr(tok, 'ld%d(ea_ + %d)' % (w, off))
            vd, fw = fpr(tok)
            return {32: '%s = vU32(ld32(ea_ + %d));', 64: '%s = vU64(ld64(ea_ + %d));', 128: '%s = ld128(ea_ + %d);'}[fw] % (vd, off)
        # load into temps first (base may be overwritten)
        if is_gpr(o[0]):
            w = width(o[0]); T = 'uint64_t'
            l1 = ('(uint64_t)(int64_t)lds32(ea_)' if sgn else 'ld%d(ea_)' % w)
            l2 = ('(uint64_t)(int64_t)lds32(ea_ + 4)' if sgn else 'ld%d(ea_ + %d)' % (w, step))
            return ['{ uint64_t ea_ = %s; %s t1_ = %s, t2_ = %s; %s %s %s }' % (ea, T, l1, l2, wr(o[0], 't1_'), wr(o[1], 't2_'), wb)]
        return ['{ uint64_t ea_ = %s; %s %s %s }' % (ea, one(o[0], 0), one(o[1], step), wb)]
    def i_ldp(self, fc, a, o): return self._ldp(fc, a, o)
    def i_ldpsw(self, fc, a, o): return self._ldp(fc, a, o, True)
    i_ldnp = i_ldp
    def i_stp(self, fc, a, o):
        ea, wb, _ = self.addr(o, 2)
        sz = self._regsize(o[0]); step = sz // 8
        def one(tok, off):
            if is_gpr(tok): return 'st%d(ea_ + %d, (%s)%s);' % (sz, off, UT[sz], rd64(tok))
            vs, fw = fpr(tok)
            return {32: 'st32(ea_ + %d, %s.s[0]);', 64: 'st64(ea_ + %d, %s.d[0]);', 128: 'st128(ea_ + %d, %s);'}[fw] % (off, vs)
        return ['{ uint64_t ea_ = %s; %s %s %s }' % (ea, one(o[0], 0), one(o[1], step), wb)]
    i_stnp = i_stp

    # acquire/release & exclusives
    def _ldacq(self, o, size, sgn=False):
        ea, wb, _ = self.addr(o, 1)
        if wb: raise Unsupported('ldar wb')
        T = UT[size]
        v = '__atomic_load_n((%s *)HP(ea_), __ATOMIC_ACQUIRE)' % T
        if sgn:
            w = width(o[0]); v = '(%s)(%s)(%s)%s' % (U(w), S(w), ST[size], v)
        return ['{ uint64_t ea_ = %s; %s }' % (ea, wr(o[0], v))]
    def _strel(self, o, size):
        ea, wb, _ = self.addr(o, 1)
        if wb: raise Unsupported('stlr wb')
        return ['{ uint64_t ea_ = %s; __atomic_store_n((%s *)HP(ea_), (%s)%s, __ATOMIC_RELEASE); }' % (ea, UT[size], UT[size], rd64(o[0]))]
    def i_ldar(self, fc, a, o): return self._ldacq(o, width(o[0]))
    def i_ldarb(self, fc, a, o): return self._ldacq(o, 8)
    def i_ldarh(self, fc, a, o): return self._ldacq(o, 16)
    i_ldapr = i_ldar; i_ldaprb = i_ldarb; i_ldaprh = i_ldarh
    i_ldlar = i_ldar; i_ldlarb = i_ldarb; i_ldlarh = i_ldarh
    i_ldapur = i_ldar; i_ldapurb = i_ldarb; i_ldapurh = i_ldarh
    def i_ldapursb(self, fc, a, o): return self._ldacq(o, 8, True)
    def i_ldapursh(self, fc, a, o): return self._ldacq(o, 16, True)
    def i_ldapursw(self, fc, a, o): return self._ldacq(o, 32, True)
    def i_stlr(self, fc, a, o): return self._strel(o, width(o[0]))
    def i_stlrb(self, fc, a, o): return self._strel(o, 8)
    def i_stlrh(self, fc, a, o): return self._strel(o, 16)
    i_stllr = i_stlr; i_stllrb = i_stlrb; i_stllrh = i_stlrh
    i_stlur = i_stlr; i_stlurb = i_stlrb; i_stlurh = i_stlrh

    def _ldx(self, o, size, acq):
        ea, wb, _ = self.addr(o, 1)
        return ['{ uint64_t ea_ = %s; %s }' % (ea, wr(o[0], 'ldx(c, ea_, %d, %d)' % (size // 8, acq)))]
    def _stx(self, o, size, rel):
        ea, wb, _ = self.addr(o, 2)
        return ['{ uint64_t ea_ = %s; %s }' % (ea, wr(o[0], 'stx(c, ea_, %s, %d, %d)' % (rd64(o[1]), size // 8, rel)))]
    def i_ldxr(self, fc, a, o): return self._ldx(o, width(o[0]), 0)
    def i_ldaxr(self, fc, a, o): return self._ldx(o, width(o[0]), 1)
    def i_ldxrb(self, fc, a, o): return self._ldx(o, 8, 0)
    def i_ldaxrb(self, fc, a, o): return self._ldx(o, 8, 1)
    def i_ldxrh(self, fc, a, o): return self._ldx(o, 16, 0)
    def i_ldaxrh(self, fc, a, o): return self._ldx(o, 16, 1)
    def i_stxr(self, fc, a, o): return self._stx(o, width(o[1]), 0)
    def i_stlxr(self, fc, a, o): return self._stx(o, width(o[1]), 1)
    def i_stxrb(self, fc, a, o): return self._stx(o, 8, 0)
    def i_stlxrb(self, fc, a, o): return self._stx(o, 8, 1)
    def i_stxrh(self, fc, a, o): return self._stx(o, 16, 0)
    def i_stlxrh(self, fc, a, o): return self._stx(o, 16, 1)
    def _ldxp(self, o, acq):
        ea, wb, _ = self.addr(o, 2); w = width(o[0])
        if w == 64:
            return ['{ uint64_t ea_ = %s, l_, h_; ldxp64(c, ea_, &l_, &h_, %d); %s %s }' % (ea, acq, wr(o[0], 'l_'), wr(o[1], 'h_'))]
        return ['{ uint64_t ea_ = %s; uint32_t l_, h_; ldxp32(c, ea_, &l_, &h_, %d); %s %s }' % (ea, acq, wr(o[0], 'l_'), wr(o[1], 'h_'))]
    def _stxp(self, o, rel):
        ea, wb, _ = self.addr(o, 3); w = width(o[1])
        return ['{ uint64_t ea_ = %s; %s }' % (ea, wr(o[0], 'stxp%d(c, ea_, %s, %s, %d)' % (w, rd(o[1]), rd(o[2]), rel)))]
    def i_ldxp(self, fc, a, o): return self._ldxp(o, 0)
    def i_ldaxp(self, fc, a, o): return self._ldxp(o, 1)
    def i_stxp(self, fc, a, o): return self._stxp(o, 0)
    def i_stlxp(self, fc, a, o): return self._stxp(o, 1)

    # ---------- floating point scalar ----------
    def i_fmov(self, fc, a, o):
        d, s = o[0], o[1]
        if is_vec(d):  # fmov v0.4s, #1.0
            vd, es, n = vec(d); v = fimm(s)
            bits = struct.unpack('<I', struct.pack('<f', v))[0] if es == 32 else struct.unpack('<Q', struct.pack('<d', v))[0]
            lanes = ' '.join('t_.%s[%d] = 0x%xull;' % (UF[es], i, bits) for i in range(n))
            return ['{ V128 t_ = vzero(); %s %s = t_; }' % (lanes, vd)]
        if is_gpr(d):
            if is_vel(s):  # fmov x0, v1.d[1]
                vs, es, i = vel(s); return [wr(d, '%s.d[%d]' % (vs, i))]
            vs, fw = fpr(s)
            return [wr(d, '%s.%s[0]' % (vs, UF[fw]))]
        if is_vel(d):  # fmov v0.d[1], x1
            vd, es, i = vel(d); return ['%s.d[%d] = %s;' % (vd, i, rd64(s))]
        vd, fw = fpr(d)
        if is_imm(s):
            v = fimm(s)
            if fw == 32: return ['%s = vU32(0x%x);' % (vd, struct.unpack('<I', struct.pack('<f', v))[0])]
            if fw == 64: return ['%s = vU64(0x%xull);' % (vd, struct.unpack('<Q', struct.pack('<d', v))[0])]
            if fw == 16: return ['%s = vU16(f2h(%r));' % (vd, v)]
        if is_gpr(s):
            return ['%s = vU%d((uint%d_t)%s);' % (vd, fw, fw, rd64(s))]
        vs, _ = fpr(s)
        return ['%s = vU%d(%s.%s[0]);' % (vd, fw, vs, UF[fw])]

    def _fsc(self, tok):
        vd, fw = fpr(tok)
        if fw == 32: return vd, 'f', '%s.f[0]' % vd, 'vS'
        if fw == 64: return vd, 'd', '%s.fd[0]' % vd, 'vD'
        if fw == 16: return vd, 'h', 'h2f(%s.h[0])' % vd, 'vH'
        raise Unsupported('fp width')

    def _fbin(self, o, fn):
        vd, t, _, mk = self._fsc(o[0]); _, _, a_, _ = self._fsc(o[1]); _, _, b_, _ = self._fsc(o[2])
        if t == 'h': return ['%s = vU16(f2h(%s_f(%s, %s)));' % (vd, fn, a_, b_)]
        return ['%s = %s(%s_%s(%s, %s));' % (vd, mk, fn, t, a_, b_)]
    def _fun(self, o, expr_f, expr_d):
        vd, t, _, mk = self._fsc(o[0]); _, _, a_, _ = self._fsc(o[1])
        if t == 'h': return ['%s = vU16(f2h(%s));' % (vd, expr_f % a_)]
        return ['%s = %s(%s);' % (vd, mk, (expr_f if t == 'f' else expr_d) % a_)]

    def i_fadd(self, fc, a, o): return vec_fbin(o, 'fadd') if is_vec(o[0]) else self._fbin(o, 'fadd')
    def i_fsub(self, fc, a, o): return vec_fbin(o, 'fsub') if is_vec(o[0]) else self._fbin(o, 'fsub')
    def i_fmul(self, fc, a, o): return vec_fbin(o, 'fmul') if is_vec(o[0]) else (fbyelem(o, 'fmul') if is_vel(o[2]) else self._fbin(o, 'fmul'))
    def i_fdiv(self, fc, a, o): return vec_fbin(o, 'fdiv') if is_vec(o[0]) else self._fbin(o, 'fdiv')
    def i_fnmul(self, fc, a, o): return self._fbin(o, 'fnmul')
    def i_fmax(self, fc, a, o): return vec_fbin(o, 'fmax') if is_vec(o[0]) else self._fbin(o, 'fmax')
    def i_fmin(self, fc, a, o): return vec_fbin(o, 'fmin') if is_vec(o[0]) else self._fbin(o, 'fmin')
    def i_fmaxnm(self, fc, a, o): return vec_fbin(o, 'fmaxnm') if is_vec(o[0]) else self._fbin(o, 'fmaxnm')
    def i_fminnm(self, fc, a, o): return vec_fbin(o, 'fminnm') if is_vec(o[0]) else self._fbin(o, 'fminnm')
    def i_fabd(self, fc, a, o): return vec_fbin(o, 'fabd') if is_vec(o[0]) else self._fbin(o, 'fabd')
    def i_frecps(self, fc, a, o): return vec_fbin(o, 'frecps') if is_vec(o[0]) else self._fbin(o, 'frecps')
    def i_frsqrts(self, fc, a, o): return vec_fbin(o, 'frsqrts') if is_vec(o[0]) else self._fbin(o, 'frsqrts')
    def i_fsqrt(self, fc, a, o): return vec_fun(o, 'fsqrt_%s(%s)') if is_vec(o[0]) else self._fun(o, 'fsqrt_f(%s)', 'fsqrt_d(%s)')
    def i_fneg(self, fc, a, o): return vec_fun(o, 'fneg_%s(%s)') if is_vec(o[0]) else self._fun(o, 'fneg_f(%s)', 'fneg_d(%s)')
    def i_fabs(self, fc, a, o): return vec_fun(o, 'fabs_%s(%s)') if is_vec(o[0]) else self._fun(o, 'fabs_f(%s)', 'fabs_d(%s)')
    def i_frecpe(self, fc, a, o): return vec_fun(o, 'frecpe_%s(%s)') if is_vec(o[0]) else self._fun(o, 'frecpe_f(%s)', 'frecpe_d(%s)')
    def i_frsqrte(self, fc, a, o): return vec_fun(o, 'frsqrte_%s(%s)') if is_vec(o[0]) else self._fun(o, 'frsqrte_f(%s)', 'frsqrte_d(%s)')
    def _frint(self, o, m):
        if is_vec(o[0]): return vec_fun(o, 'frint_%%s(%%s, %d)' % m)
        return self._fun(o, 'frint_f(%%s, %d)' % m, 'frint_d(%%s, %d)' % m)
    def i_frintn(self, fc, a, o): return self._frint(o, 0)
    def i_frintp(self, fc, a, o): return self._frint(o, 1)
    def i_frintm(self, fc, a, o): return self._frint(o, 2)
    def i_frintz(self, fc, a, o): return self._frint(o, 3)
    def i_frinta(self, fc, a, o): return self._frint(o, 4)
    def i_frintx(self, fc, a, o): return self._frint(o, 0)
    def i_frinti(self, fc, a, o): return self._frint(o, 0)

    def _fma4(self, o, fn):
        vd, t, _, mk = self._fsc(o[0]); _, _, n_, _ = self._fsc(o[1]); _, _, m_, _ = self._fsc(o[2]); _, _, a_, _ = self._fsc(o[3])
        if t == 'h': raise Unsupported('half fma')
        return ['%s = %s(%s_%s(%s, %s, %s));' % (vd, mk, fn, t, n_, m_, a_)]
    def i_fmadd(self, fc, a, o): return self._fma4(o, 'fmadd')
    def i_fmsub(self, fc, a, o): return self._fma4(o, 'fmsub')
    def i_fnmadd(self, fc, a, o): return self._fma4(o, 'fnmadd')
    def i_fnmsub(self, fc, a, o): return self._fma4(o, 'fnmsub')
    def i_fmla(self, fc, a, o): return vec_fma(o, False)
    def i_fmls(self, fc, a, o): return vec_fma(o, True)

    def _fcmp(self, fc, o, sig):
        fc.uses_flags = True
        vd, t, a_, _ = self._fsc(o[0])
        if is_imm(o[1]): b_ = '0.0'
        else: _, _, b_, _ = self._fsc(o[1])
        if t == 'h': return ['F = fcmp_f(%s, %s);' % (a_, b_)]
        return ['F = fcmp_%s(%s, %s);' % (t, a_, b_)]
    def i_fcmp(self, fc, a, o): return self._fcmp(fc, o, False)
    def i_fcmpe(self, fc, a, o): return self._fcmp(fc, o, True)
    def _fccmp(self, fc, o):
        fc.uses_flags = True
        _, t, a_, _ = self._fsc(o[0]); _, _, b_, _ = self._fsc(o[1])
        return ['if (%s) { F = fcmp_%s(%s, %s); } else { F = flags_unpack(%d); }' % (cond(o[3]), 'f' if t == 'h' else t, a_, b_, imm(o[2]))]
    def i_fccmp(self, fc, a, o): return self._fccmp(fc, o)
    def i_fccmpe(self, fc, a, o): return self._fccmp(fc, o)
    def i_fcsel(self, fc, a, o):
        fc.uses_flags = True
        vd, fw = fpr(o[0]); vn, _ = fpr(o[1]); vm, _ = fpr(o[2])
        return ['%s = vU%d(%s ? %s.%s[0] : %s.%s[0]);' % (vd, fw, cond(o[3]), vn, UF[fw], vm, UF[fw])]

    def i_fcvt(self, fc, a, o):
        vd, dw = fpr(o[0]); vs, sw = fpr(o[1])
        if sw == 32 and dw == 64: return ['%s = vD(fcvt_f_d(%s.f[0]));' % (vd, vs)]
        if sw == 64 and dw == 32: return ['%s = vS(fcvt_d_f(%s.fd[0]));' % (vd, vs)]
        if sw == 16 and dw == 32: return ['%s = vS(h2f(%s.h[0]));' % (vd, vs)]
        if sw == 16 and dw == 64: return ['%s = vD((double)h2f(%s.h[0]));' % (vd, vs)]
        if sw == 32 and dw == 16: return ['%s = vU16(f2h(%s.f[0]));' % (vd, vs)]
        if sw == 64 and dw == 16: return ['%s = vU16(d2h(%s.fd[0]));' % (vd, vs)]
        raise Unsupported('fcvt')

    def _fcvti(self, fc, a, o, mode, sgn):
        if is_vec(o[0]): return vec_fcvti(o, mode, sgn)
        if is_fpr(o[0]):  # scalar SIMD form: fcvtzs s0, s1
            vd, dw = fpr(o[0]); vs, sw = fpr(o[1])
            t = 'f' if sw == 32 else 'd'
            fn = 'cvt_%s_%s%d' % (t, 's' if sgn else 'u', dw)
            src = '%s.%s[0]' % (vs, FF[sw])
            if len(o) > 2: src = 'ldexp((double)%s, %d)' % (src, imm(o[2])); fn = 'cvt_d_%s%d' % ('s' if sgn else 'u', dw)
            return ['%s = vU%d((uint%d_t)%s(%s, %d));' % (vd, dw, dw, fn, src, mode)]
        w = width(o[0]); vs, sw = fpr(o[1])
        if sw == 16:
            src = '(double)h2f(%s.h[0])' % vs; t = 'd'
        else:
            src = '%s.%s[0]' % (vs, FF[sw]); t = 'f' if sw == 32 else 'd'
        if len(o) > 2:  # fixed point
            src = 'ldexp((double)%s, %d)' % (src, imm(o[2])); t = 'd'
        fn = 'cvt_%s_%s%d' % (t, 's' if sgn else 'u', w)
        return [wr(o[0], '(%s)%s(%s, %d)' % (U(w), fn, src, mode))]
    def i_fcvtzs(self, fc, a, o): return self._fcvti(fc, a, o, 3, True)
    def i_fcvtzu(self, fc, a, o): return self._fcvti(fc, a, o, 3, False)
    def i_fcvtms(self, fc, a, o): return self._fcvti(fc, a, o, 2, True)
    def i_fcvtmu(self, fc, a, o): return self._fcvti(fc, a, o, 2, False)
    def i_fcvtps(self, fc, a, o): return self._fcvti(fc, a, o, 1, True)
    def i_fcvtpu(self, fc, a, o): return self._fcvti(fc, a, o, 1, False)
    def i_fcvtns(self, fc, a, o): return self._fcvti(fc, a, o, 0, True)
    def i_fcvtnu(self, fc, a, o): return self._fcvti(fc, a, o, 0, False)
    def i_fcvtas(self, fc, a, o): return self._fcvti(fc, a, o, 4, True)
    def i_fcvtau(self, fc, a, o): return self._fcvti(fc, a, o, 4, False)

    def _icvtf(self, fc, a, o, sgn):
        if is_vec(o[0]): return vec_icvtf(o, sgn)
        vd, dw = fpr(o[0])
        if is_fpr(o[1]):  # scalar simd: scvtf s0, s1
            vs, sw = fpr(o[1])
            src = '(%s)%s.%s[0]' % ((ST if sgn else UT)[sw], vs, UF[sw])
        else:
            sw = width(o[1])
            src = '(%s)%s' % ((ST if sgn else UT)[sw], rd(o[1]))
        T = {32: 'float', 64: 'double', 16: 'float'}[dw]
        e = '(%s)%s' % (T, src)
        if len(o) > 2:
            fb = imm(o[2])
            # exact: convert then scale by power of two (exact unless underflow)
            e = '(%s)ldexp((double)(%s), -%d)' % (T, e, fb) if dw == 64 else '(float)ldexpf(%s, -%d)' % (e, fb)
        if dw == 32: return ['%s = vS(%s);' % (vd, e)]
        if dw == 64: return ['%s = vD(%s);' % (vd, e)]
        return ['%s = vU16(f2h(%s));' % (vd, e)]
    def i_scvtf(self, fc, a, o): return self._icvtf(fc, a, o, True)
    def i_ucvtf(self, fc, a, o): return self._icvtf(fc, a, o, False)

def ops_str(o): return ', '.join(o)
def zr_of(tok): return 'xzr' if width(tok) == 64 else 'wzr'

# ----------------------------------------------------------------------------------
# NEON
# ----------------------------------------------------------------------------------
def lanes(n): return n

def vfinish(vd, es, n, tmp='t_'):
    return '%s = %s;' % (vd, tmp if es * n == 128 else 'vlo(%s)' % tmp)

def scalar_int_bin(o, op):
    vd, w = fpr(o[0]); vn, _ = fpr(o[1]); vm, _ = fpr(o[2])
    if w != 64: raise Unsupported('scalar int op width')
    return ['%s = vU64(%s.d[0] %s %s.d[0]);' % (vd, vn, op, vm)]

def lane_loop(vd, es, n, expr, srcs, signed=False, fp=False, keep_d=False):
    f = FF[es] if fp else (SF[es] if signed else UF[es])
    T = ('float' if es == 32 else 'double') if fp else (ST if signed else UT)[es]
    decl = ' '.join('V128 %s = %s;' % (k, v) for k, v in srcs)
    init = 'V128 t_ = %s;' % ('d_' if keep_d else 'vzero()')
    body = 'for (int i = 0; i < %d; i++) t_.%s[i] = (%s)(%s);' % (n, f, T, expr)
    return ['{ %s %s %s %s }' % (decl, init, body, vfinish(vd, es, n))]

VBIN_INT = {
    'add': ('a_.{u}[i] + b_.{u}[i]', False), 'sub': ('a_.{u}[i] - b_.{u}[i]', False), 'mul': ('(uint64_t)a_.{u}[i] * b_.{u}[i]', False),
    'umax': ('a_.{u}[i] > b_.{u}[i] ? a_.{u}[i] : b_.{u}[i]', False), 'umin': ('a_.{u}[i] < b_.{u}[i] ? a_.{u}[i] : b_.{u}[i]', False),
    'smax': ('a_.{s}[i] > b_.{s}[i] ? a_.{s}[i] : b_.{s}[i]', True), 'smin': ('a_.{s}[i] < b_.{s}[i] ? a_.{s}[i] : b_.{s}[i]', True),
    'cmeq': ('a_.{u}[i] == b_.{u}[i] ? -1 : 0', False), 'cmtst': ('(a_.{u}[i] & b_.{u}[i]) ? -1 : 0', False),
    'cmhi': ('a_.{u}[i] > b_.{u}[i] ? -1 : 0', False), 'cmhs': ('a_.{u}[i] >= b_.{u}[i] ? -1 : 0', False),
    'cmgt': ('a_.{s}[i] > b_.{s}[i] ? -1 : 0', False), 'cmge': ('a_.{s}[i] >= b_.{s}[i] ? -1 : 0', False),
    'uabd': ('a_.{u}[i] > b_.{u}[i] ? a_.{u}[i] - b_.{u}[i] : b_.{u}[i] - a_.{u}[i]', False),
    'sabd': ('a_.{s}[i] > b_.{s}[i] ? (uint64_t)((int64_t)a_.{s}[i] - b_.{s}[i]) : (uint64_t)((int64_t)b_.{s}[i] - a_.{s}[i])', False),
    'urhadd': ('(uint64_t)(((uint64_t)a_.{u}[i] + b_.{u}[i] + 1) >> 1)', False), 'uhadd': ('(uint64_t)(((uint64_t)a_.{u}[i] + b_.{u}[i]) >> 1)', False),
    'srhadd': ('(int64_t)(((int64_t)a_.{s}[i] + b_.{s}[i] + 1) >> 1)', True), 'shadd': ('(int64_t)(((int64_t)a_.{s}[i] + b_.{s}[i]) >> 1)', True),
    'uhsub': ('(uint64_t)(((uint64_t)a_.{u}[i] - b_.{u}[i]) >> 1)', False), 'shsub': ('(int64_t)(((int64_t)a_.{s}[i] - b_.{s}[i]) >> 1)', True),
    'uqadd': ('sat_uu((uint64_t)a_.{u}[i] + b_.{u}[i], {es})', False), 'uqsub': ('a_.{u}[i] > b_.{u}[i] ? a_.{u}[i] - b_.{u}[i] : 0', False),
    'sqadd': ('sat_s((int64_t)a_.{s}[i] + b_.{s}[i], {es})', True), 'sqsub': ('sat_s((int64_t)a_.{s}[i] - b_.{s}[i], {es})', True),
    'mla': ('d_.{u}[i] + (uint64_t)a_.{u}[i] * b_.{u}[i]', False), 'mls': ('d_.{u}[i] - (uint64_t)a_.{u}[i] * b_.{u}[i]', False),
    'ushl': ('vshl_u(a_.{u}[i], (int8_t)b_.{u}[i], {es})', False), 'sshl': ('vshl_s(a_.{s}[i], (int8_t)b_.{u}[i], {es})', True),
    'urshl': ('vrshl_u(a_.{u}[i], (int8_t)b_.{u}[i], {es})', False), 'srshl': ('vrshl_s(a_.{s}[i], (int8_t)b_.{u}[i], {es})', True),
    'uqshl': ('vqshl_u(a_.{u}[i], (int8_t)b_.{u}[i], {es})', False), 'sqshl': ('vqshl_s(a_.{s}[i], (int8_t)b_.{u}[i], {es})', True),
    'sqdmulh': ('sat_s(((int64_t)a_.{s}[i] * b_.{s}[i] * 2) >> {es}, {es})', True),
    'sqrdmulh': ('sat_s((((int64_t)a_.{s}[i] * b_.{s}[i] * 2) + (1ll << ({es} - 1))) >> {es}, {es})', True),
    'pmul': ('pmul8(a_.b[i], b_.b[i])', False),
    'uaba': ('d_.{u}[i] + (a_.{u}[i] > b_.{u}[i] ? a_.{u}[i] - b_.{u}[i] : b_.{u}[i] - a_.{u}[i])', False),
    'saba': ('d_.{u}[i] + (a_.{s}[i] > b_.{s}[i] ? (uint64_t)((int64_t)a_.{s}[i] - b_.{s}[i]) : (uint64_t)((int64_t)b_.{s}[i] - a_.{s}[i]))', False),
}

SAT64 = {'sqadd': 'sqadd64(a_.{s}[i], b_.{s}[i])', 'sqsub': 'sqsub64(a_.{s}[i], b_.{s}[i])', 'uqadd': 'uqadd64(a_.{u}[i], b_.{u}[i])'}

def vec_bin(tr, fc, a, mn, o):
    if mn not in VBIN_INT: raise Unsupported(mn)
    if is_fpr(o[0]):   # scalar form (sqadd s0, s1, s2 ...): one lane of the element width, rest of the register zeroed
        if mn not in ('uqadd', 'uqsub', 'sqadd', 'sqsub'): raise Unsupported('scalar ' + mn)
        vd, es = fpr(o[0]); vn, _ = fpr(o[1]); vm, _ = fpr(o[2])
        expr, sgn = VBIN_INT[mn]
        expr = SAT64.get(mn, expr) if es == 64 else expr
        expr = expr.format(u=UF[es], s=SF[es], es=es)
        return lane_loop(vd, es, 1, expr, [('a_', vn), ('b_', vm)], signed=sgn)
    vd, es, n = vec(o[0])
    if es == 128: raise Unsupported('1q')
    expr, sgn = VBIN_INT[mn]
    if es == 64 and mn in ('sqdmulh', 'sqrdmulh'): raise Unsupported('64-bit sqdmulh')
    if es == 64: expr = SAT64.get(mn, expr)   # 64-bit lanes: the sum itself can overflow int64
    expr = expr.format(u=UF[es], s=SF[es], es=es)
    srcs = [('a_', vec(o[1])[0])]
    if is_vel(o[2]):
        vm, es2, idx = vel(o[2])
        srcs.append(('b_', 'vdupl_%d(%s, %d)' % (es2, vm, idx)))
    else:
        srcs.append(('b_', vec(o[2])[0]))
    keep = 'd_' in expr
    if keep: srcs.append(('d_', vd))
    return lane_loop(vd, es, n, expr, srcs, signed=sgn, keep_d=False) if not keep else \
        ['{ %s V128 t_ = vzero(); for (int i = 0; i < %d; i++) t_.%s[i] = (%s)(%s); %s }' % (
            ' '.join('V128 %s = %s;' % (k, v) for k, v in srcs), n, UF[es], UT[es], expr, vfinish(vd, es, n))]

def vec_logic(o, op, inv=False):
    vd, es, n = vec(o[0])
    if is_imm(o[1]):  # orr/bic v0.4s, #imm{, lsl #n}
        v = imm(o[1])
        if len(o) > 2: v <<= imm(o[2].split()[1])
        lanesz = es
        if inv: v = (~v) & ((1 << lanesz) - 1)
        st = ' '.join('t_.%s[%d] %s= 0x%xull;' % (UF[es], i, op, v) for i in range(n))
        return ['{ V128 t_ = %s; %s %s }' % (vd, st, vfinish(vd, es, n))]
    vn = vec(o[1])[0]; vm = vec(o[2])[0]
    b = '~%s.d[i]' % vm if inv else '%s.d[i]' % vm
    nd = 2 if es * n == 128 else 1
    return ['{ V128 t_ = vzero(); for (int i = 0; i < %d; i++) t_.d[i] = %s.d[i] %s %s; %s = t_; }' % (nd, vn, op, b, vd)]

def vec_bsl(tr, fc, a, mn, o):
    vd, es, n = vec(o[0]); vn = vec(o[1])[0]; vm = vec(o[2])[0]
    nd = 2 if es * n == 128 else 1
    e = {'bsl': '(m_ & a_) | (~m_ & b_)', 'bit': '(b_ & a_) | (~b_ & m_)', 'bif': '(~b_ & a_) | (b_ & m_)'}[mn]
    # bsl: d = (d & n) | (~d & m); bit: d = (m & n) | (~m & d); bif: d = (~m & n) | (m & d)
    if mn == 'bsl': e = '(d_ & n_) | (~d_ & m_)'
    elif mn == 'bit': e = '(m_ & n_) | (~m_ & d_)'
    else: e = '(~m_ & n_) | (m_ & d_)'
    return ['{ V128 t_ = vzero(); for (int i = 0; i < %d; i++) { uint64_t d_ = %s.d[i], n_ = %s.d[i], m_ = %s.d[i]; t_.d[i] = %s; } %s = t_; }' % (nd, vd, vn, vm, e, vd)]

VUN = {
    'neg': ('(uint64_t)(0 - (uint64_t)a_.{u}[i])', False), 'abs': ('a_.{s}[i] < 0 ? (uint64_t)(0 - (uint64_t)a_.{s}[i]) : (uint64_t)a_.{s}[i]', False),
    'not': ('~a_.{u}[i]', False), 'cnt': ('popcnt8(a_.b[i])', False),
    'cmeq0': ('a_.{u}[i] == 0 ? -1 : 0', False), 'cmgt0': ('a_.{s}[i] > 0 ? -1 : 0', False), 'cmge0': ('a_.{s}[i] >= 0 ? -1 : 0', False),
    'cmlt0': ('a_.{s}[i] < 0 ? -1 : 0', False), 'cmle0': ('a_.{s}[i] <= 0 ? -1 : 0', False),
    'clz': ('vclz(a_.{u}[i], {es})', False), 'cls': ('vcls(a_.{s}[i], {es})', False), 'rbit': ('(uint8_t)(rbit32(a_.b[i]) >> 24)', False),
    'sqabs': ('sat_s(a_.{s}[i] < 0 ? -(int64_t)a_.{s}[i] : a_.{s}[i], {es})', True), 'sqneg': ('sat_s(-(int64_t)a_.{s}[i], {es})', True),
}
def vec_un(tr, fc, a, mn, o):
    vd, es, n = vec(o[0])
    key = mn
    if mn.startswith('cm') and len(o) > 2: key = mn + '0'
    if mn == 'mvn': key = 'not'
    if key not in VUN: raise Unsupported(mn)
    expr, sgn = VUN[key]
    if key in ('not', 'cnt', 'rbit'): es_l, n_l = 8, (16 if es * n == 128 else 8)
    else: es_l, n_l = es, n
    expr = expr.format(u=UF[es_l], s=SF[es_l], es=es_l)
    return lane_loop(vd, es_l, n_l, expr, [('a_', vec(o[1])[0])], signed=sgn)

def vec_cmp(tr, fc, a, mn, o):
    if len(o) > 2 and is_imm(o[2]):
        if mn in ('cmeq', 'cmgt', 'cmge', 'cmlt', 'cmle'): return vec_un(tr, fc, a, mn, o)
        if mn.startswith('fcm'): return vec_fcmp(o, mn, True)
    if mn.startswith('fcm') or mn in ('facge', 'facgt'): return vec_fcmp(o, mn, False)
    if is_fpr(o[0]):  # scalar cmXX d0, d1, d2
        vd, w = fpr(o[0]); vn, _ = fpr(o[1])
        if w != 64: raise Unsupported('scalar cmp width')
        if is_imm(o[2]):
            op = {'cmeq': '==', 'cmgt': '>', 'cmge': '>=', 'cmlt': '<', 'cmle': '<='}[mn]
            return ['%s = vU64((int64_t)%s.d[0] %s 0 ? ~0ull : 0);' % (vd, vn, op)]
        vm, _ = fpr(o[2])
        op = {'cmeq': ('==', 'uint64_t'), 'cmgt': ('>', 'int64_t'), 'cmge': ('>=', 'int64_t'), 'cmhi': ('>', 'uint64_t'), 'cmhs': ('>=', 'uint64_t'), 'cmtst': ('&', 'uint64_t')}[mn]
        return ['%s = vU64(((%s)%s.d[0] %s (%s)%s.d[0]) ? ~0ull : 0);' % (vd, op[1], vn, op[0], op[1], vm)]
    return vec_bin(tr, fc, a, mn, o)

def vec_fcmp(o, mn, zero):
    if is_fpr(o[0]):
        vd, w = fpr(o[0]); vn, _ = fpr(o[1]); f = FF[w]
        b = '0.0' if zero else '%s.%s[0]' % (fpr(o[2])[0], f)
        aa = '%s.%s[0]' % (vn, f)
        if mn in ('facge', 'facgt'): aa = 'fabs(%s)' % aa; b = 'fabs(%s)' % b
        op = {'fcmeq': '==', 'fcmge': '>=', 'fcmgt': '>', 'fcmle': '<=', 'fcmlt': '<', 'facge': '>=', 'facgt': '>'}[mn]
        return ['%s = vU%d((%s %s %s) ? (uint%d_t)~0ull : 0);' % (vd, w, aa, op, b, w)]
    vd, es, n = vec(o[0]); vn = vec(o[1])[0]
    if es not in (32, 64): raise Unsupported('fcm half')
    f = FF[es]
    b = '0.0' if zero else '%s.%s[i]' % (vec(o[2])[0], f)
    aa = '%s.%s[i]' % (vn, f)
    if mn in ('facge', 'facgt'): aa = 'fabs(%s)' % aa; b = 'fabs(%s)' % b
    op = {'fcmeq': '==', 'fcmge': '>=', 'fcmgt': '>', 'fcmle': '<=', 'fcmlt': '<', 'facge': '>=', 'facgt': '>'}[mn]
    return ['{ V128 t_ = vzero(); for (int i = 0; i < %d; i++) t_.%s[i] = (%s %s %s) ? (%s)~0ull : 0; %s }' % (n, UF[es], aa, op, b, UT[es], vfinish(vd, es, n))]

def vec_fbin(o, fn):
    vd, es, n = vec(o[0])
    if es not in (32, 64): raise Unsupported('half vec')
    t = 'f' if es == 32 else 'd'; f = FF[es]
    vn = vec(o[1])[0]
    if is_vel(o[2]):
        vm, es2, idx = vel(o[2]); b = 'm_.%s[%d]' % (f, idx)
    else:
        vm = vec(o[2])[0]; b = 'm_.%s[i]' % f
    return ['{ V128 a_ = %s, m_ = %s; V128 t_ = vzero(); for (int i = 0; i < %d; i++) t_.%s[i] = %s_%s(a_.%s[i], %s); %s }' % (
        vn, vm, n, f, fn, t, f, b, vfinish(vd, es, n))]

def fbyelem(o, fn):
    # scalar by element: fmul s0, s1, v2.s[1]
    vd, w = fpr(o[0]); vn, _ = fpr(o[1]); vm, es, idx = vel(o[2])
    t = 'f' if w == 32 else 'd'; f = FF[w]
    mk = 'vS' if w == 32 else 'vD'
    return ['%s = %s(%s_%s(%s.%s[0], %s.%s[%d]));' % (vd, mk, fn, t, vn, f, vm, f, idx)]

def vec_fun(o, tmpl):
    vd, es, n = vec(o[0])
    if es not in (32, 64): raise Unsupported('half vec')
    t = 'f' if es == 32 else 'd'; f = FF[es]
    e = tmpl % (t, 'a_.%s[i]' % f)
    return ['{ V128 a_ = %s; V128 t_ = vzero(); for (int i = 0; i < %d; i++) t_.%s[i] = %s; %s }' % (vec(o[1])[0], n, f, e, vfinish(vd, es, n))]

def vec_fma(o, sub):
    if is_fpr(o[0]):  # scalar by element fmla s0, s1, v2.s[1]
        vd, w = fpr(o[0]); vn, _ = fpr(o[1]); vm, es, idx = vel(o[2]); t = 'f' if w == 32 else 'd'; f = FF[w]
        n_ = '%s.%s[0]' % (vn, f)
        if sub: n_ = 'fneg_%s(%s)' % (t, n_)
        return ['%s = %s(fmuladd_%s(%s.%s[0], %s, %s.%s[%d]));' % (vd, 'vS' if w == 32 else 'vD', t, vd, f, n_, vm, f, idx)]
    vd, es, n = vec(o[0])
    if es not in (32, 64): raise Unsupported('half fmla')
    t = 'f' if es == 32 else 'd'; f = FF[es]
    if is_vel(o[2]):
        vm, es2, idx = vel(o[2]); b = 'm_.%s[%d]' % (f, idx); msrc = vm
    else:
        msrc = vec(o[2])[0]; b = 'm_.%s[i]' % f
    n_ = 'a_.%s[i]' % f
    if sub: n_ = 'fneg_%s(%s)' % (t, n_)
    return ['{ V128 a_ = %s, m_ = %s, d_ = %s; V128 t_ = vzero(); for (int i = 0; i < %d; i++) t_.%s[i] = fmuladd_%s(d_.%s[i], %s, %s); %s }' % (
        vec(o[1])[0], msrc, vd, n, f, t, f, n_, b, vfinish(vd, es, n))]

def vec_fcmp_wrap(tr, fc, a, mn, o): return vec_cmp(tr, fc, a, mn, o)

def vec_fcvti(o, mode, sgn):
    vd, es, n = vec(o[0]); vn = vec(o[1])[0]
    t = 'f' if es == 32 else 'd'
    fn = 'cvt_%s_%s%d' % (t, 's' if sgn else 'u', es)
    src = 'a_.%s[i]' % FF[es]
    if len(o) > 2: src = 'ldexp((double)%s, %d)' % (src, imm(o[2])); fn = 'cvt_d_%s%d' % ('s' if sgn else 'u', es)
    return ['{ V128 a_ = %s; V128 t_ = vzero(); for (int i = 0; i < %d; i++) t_.%s[i] = (%s)%s(%s, %d); %s }' % (vn, n, UF[es], UT[es], fn, src, mode, vfinish(vd, es, n))]

def vec_icvtf(o, sgn):
    vd, es, n = vec(o[0]); vn = vec(o[1])[0]
    T = 'float' if es == 32 else 'double'
    src = '(%s)(%s)a_.%s[i]' % (T, (ST if sgn else UT)[es], UF[es])
    if len(o) > 2:
        src = '(%s)ldexp(%s, -%d)' % (T, src, imm(o[2])) if es == 64 else 'ldexpf(%s, -%d)' % (src, imm(o[2]))
    return ['{ V128 a_ = %s; V128 t_ = vzero(); for (int i = 0; i < %d; i++) t_.%s[i] = %s; %s }' % (vn, n, FF[es], src, vfinish(vd, es, n))]

def vec_rev(o, cont):
    vd, es, n = vec(o[0]); vn = vec(o[1])[0]
    per = cont // es
    return ['{ V128 a_ = %s; V128 t_ = vzero(); for (int i = 0; i < %d; i++) t_.%s[i] = a_.%s[(i / %d) * %d + (%d - 1 - i %% %d)]; %s }' % (
        vn, n, UF[es], UF[es], per, per, per, per, vfinish(vd, es, n))]

def vec_widen(tr, fc, a, mn, o):
    """long ops: dst lanes 2x wider than sources. {u,s}{mull,addl,subl,abdl,mlal,mlsl}[2], {u,s}addw/subw[2], {u,s}shll[2]/{u,s}xtl[2], shll"""
    vd, des, dn = vec(o[0])
    two = mn.endswith('2')
    base = mn[:-1] if two else mn
    sgn = base[0] == 's'
    ses = des // 2
    F = SF[ses] if sgn else UF[ses]
    W = 'int64_t' if sgn else 'uint64_t'
    off = dn if two else 0
    def src(tok):
        return vec(tok)[0]
    lines = []
    if base in ('ushll', 'sshll', 'uxtl', 'sxtl', 'shll'):
        sh = imm(o[2]) if len(o) > 2 else 0
        if base == 'shll': F = UF[ses]; W = 'uint64_t'
        e = '(%s)((%s)a_.%s[i + %d] << %d)' % (UT[des], W, F, off, sh)
        srcs = [('a_', src(o[1]))]
    elif base in ('umull', 'smull', 'uaddl', 'saddl', 'usubl', 'ssubl', 'uabdl', 'sabdl'):
        op = {'mull': '*', 'addl': '+', 'subl': '-'}.get(base[1:])
        if is_vel(o[2]):
            vm, es2, idx = vel(o[2]); bexpr = '(%s)m_.%s[%d]' % (W, F, idx); msrc = vm
        else:
            msrc = src(o[2]); bexpr = '(%s)m_.%s[i + %d]' % (W, F, off)
        aexpr = '(%s)a_.%s[i + %d]' % (W, F, off)
        if base[1:] == 'abdl': e = '(%s)(%s > %s ? %s - %s : %s - %s)' % (UT[des], aexpr, bexpr, aexpr, bexpr, bexpr, aexpr)
        else: e = '(%s)(%s %s %s)' % (UT[des], aexpr, op, bexpr)
        srcs = [('a_', src(o[1])), ('m_', msrc)]
    elif base in ('umlal', 'smlal', 'umlsl', 'smlsl', 'uabal', 'sabal'):
        if is_vel(o[2]):
            vm, es2, idx = vel(o[2]); bexpr = '(%s)m_.%s[%d]' % (W, F, idx); msrc = vm
        else:
            msrc = src(o[2]); bexpr = '(%s)m_.%s[i + %d]' % (W, F, off)
        aexpr = '(%s)a_.%s[i + %d]' % (W, F, off)
        if base[1:] == 'abal': prod = '(%s > %s ? %s - %s : %s - %s)' % (aexpr, bexpr, aexpr, bexpr, bexpr, aexpr); opx = '+'
        else: prod = '(%s * %s)' % (aexpr, bexpr); opx = '-' if base in ('umlsl', 'smlsl') else '+'
        e = '(%s)(d_.%s[i] %s (%s)%s)' % (UT[des], UF[des], opx, UT[des], prod)
        srcs = [('a_', src(o[1])), ('m_', msrc), ('d_', vd)]
    elif base in ('uaddw', 'saddw', 'usubw', 'ssubw'):
        op = '+' if 'add' in base else '-'
        Wd = SF[des] if sgn else UF[des]
        e = '(%s)((%s)a_.%s[i] %s (%s)m_.%s[i + %d])' % (UT[des], W, Wd, op, W, F, off)
        srcs = [('a_', src(o[1])), ('m_', src(o[2]))]
    else:
        raise Unsupported(mn)
    decl = ' '.join('V128 %s = %s;' % (k, v) for k, v in srcs)
    return ['{ %s V128 t_ = vzero(); for (int i = 0; i < %d; i++) t_.%s[i] = %s; %s = t_; }' % (decl, dn, UF[des], e, vd)]

def vec_narrow(tr, fc, a, mn, o):
    """xtn[2], sqxtn[2], uqxtn[2], sqxtun[2], shrn[2], rshrn[2], sqshrn, uqshrn, sqshrun, sqrshrun, uqrshrn, sqrshrn, addhn, subhn, raddhn, rsubhn"""
    two = mn.endswith('2')
    base = mn[:-1] if two else mn
    if is_fpr(o[0]):  # scalar narrowing: sqxtn s0, d1
        vd, dw = fpr(o[0]); vs, sw = fpr(o[1]); des, ses, n = dw, sw, 1; off = 0; scalar = True
        srcA = vs
    else:
        vd, des, n = vec(o[0]); _, ses, sn = vec(o[1]); off = n if two else 0; scalar = False
        srcA = vec(o[1])[0]
        if two: n = sn
    sh = imm(o[2]) if len(o) > 2 and is_imm(o[2]) else 0
    S_, U_ = SF[ses], UF[ses]
    if base == 'xtn': e = '(%s)a_.%s[i]' % (UT[des], U_)
    elif base == 'sqxtn': e = '(%s)sat_s(a_.%s[i], %d)' % (UT[des], S_, des)
    elif base == 'uqxtn': e = '(%s)sat_uu(a_.%s[i], %d)' % (UT[des], U_, des)
    elif base == 'sqxtun': e = '(%s)sat_u(a_.%s[i], %d)' % (UT[des], S_, des)
    elif base == 'shrn': e = '(%s)(a_.%s[i] >> %d)' % (UT[des], U_, sh)
    elif base == 'rshrn': e = '(%s)(((u128)a_.%s[i] + (1ull << (%d - 1))) >> %d)' % (UT[des], U_, sh, sh)
    elif base == 'sqshrn': e = '(%s)sat_s((int64_t)a_.%s[i] >> %d, %d)' % (UT[des], S_, sh, des)
    elif base == 'uqshrn': e = '(%s)sat_uu((uint64_t)a_.%s[i] >> %d, %d)' % (UT[des], U_, sh, des)
    elif base == 'sqshrun': e = '(%s)sat_u((int64_t)a_.%s[i] >> %d, %d)' % (UT[des], S_, sh, des)
    elif base == 'sqrshrun': e = '(%s)sat_u((int64_t)(((s128)a_.%s[i] + (1ll << (%d - 1))) >> %d), %d)' % (UT[des], S_, sh, sh, des)
    elif base == 'sqrshrn': e = '(%s)sat_s((int64_t)(((s128)a_.%s[i] + (1ll << (%d - 1))) >> %d), %d)' % (UT[des], S_, sh, sh, des)
    elif base == 'uqrshrn': e = '(%s)sat_uu((uint64_t)(((u128)a_.%s[i] + (1ull << (%d - 1))) >> %d), %d)' % (UT[des], U_, sh, sh, des)
    elif base in ('addhn', 'subhn', 'raddhn', 'rsubhn'):
        op = '+' if 'add' in base else '-'
        rnd = ' + (%s)(1ull << %d)' % (UT[ses], des - 1) if base.startswith('r') else ''
        e = '(%s)((%s)((%s)(a_.%s[i] %s b_.%s[i])%s) >> %d)' % (UT[des], UT[ses], UT[ses], U_, op, U_, rnd, des)
    else:
        raise Unsupported(mn)
    srcs = 'V128 a_ = %s;' % srcA
    if base in ('addhn', 'subhn', 'raddhn', 'rsubhn'): srcs += ' V128 b_ = %s;' % vec(o[2])[0]
    if scalar:
        return ['{ %s V128 t_ = vzero(); { int i = 0; t_.%s[0] = %s; } %s = t_; }' % (srcs, UF[des], e, vd)]
    if two:
        return ['{ %s V128 t_ = %s; for (int i = 0; i < %d; i++) t_.%s[i + %d] = %s; %s = t_; }' % (srcs, vd, n, UF[des], n, e, vd)]
    return ['{ %s V128 t_ = vzero(); for (int i = 0; i < %d; i++) t_.%s[i] = %s; %s = t_; }' % (srcs, n, UF[des], e, vd)]

def vec_shift_imm(tr, fc, a, mn, o):
    """shl, ushr, sshr, usra, ssra, urshr, srshr, ursra, srsra, sli, sri, sqshl/uqshl imm, sqshlu"""
    if is_fpr(o[0]):
        vd, w = fpr(o[0]); vs, _ = fpr(o[1]); es, n = w, 1; srcv = vs
        if w != 64: raise Unsupported('scalar shift width')
    else:
        vd, es, n = vec(o[0]); srcv = vec(o[1])[0]
    sh = imm(o[2])
    U_, S_ = UF[es], SF[es]
    acc = False
    if mn == 'shl': e = '(%s)(a_.%s[i] << %d)' % (UT[es], U_, sh)
    elif mn == 'ushr': e = '0' if sh >= es else '(%s)(a_.%s[i] >> %d)' % (UT[es], U_, sh)
    elif mn == 'sshr': e = '(%s)(a_.%s[i] >> %d)' % (UT[es], S_, min(sh, es - 1))
    elif mn == 'usra': e = '(%s)(d_.%s[i] + %s)' % (UT[es], U_, '0' if sh >= es else '(a_.%s[i] >> %d)' % (U_, sh)); acc = True
    elif mn == 'ssra': e = '(%s)(d_.%s[i] + (%s)(a_.%s[i] >> %d))' % (UT[es], U_, UT[es], S_, min(sh, es - 1)); acc = True
    elif mn == 'urshr': e = '(%s)(((u128)a_.%s[i] + (1ull << (%d - 1))) >> %d)' % (UT[es], U_, sh, sh)
    elif mn == 'srshr': e = '(%s)(((s128)a_.%s[i] + (1ll << (%d - 1))) >> %d)' % (UT[es], S_, sh, sh)
    elif mn == 'ursra': e = '(%s)(d_.%s[i] + (%s)(((u128)a_.%s[i] + (1ull << (%d - 1))) >> %d))' % (UT[es], U_, UT[es], U_, sh, sh); acc = True
    elif mn == 'srsra': e = '(%s)(d_.%s[i] + (%s)(((s128)a_.%s[i] + (1ll << (%d - 1))) >> %d))' % (UT[es], U_, UT[es], S_, sh, sh); acc = True
    elif mn == 'sli':
        m = ((1 << es) - 1) & ~(((1 << es) - 1) >> (es - sh) if sh else 0)
        m = (((1 << es) - 1) << sh) & ((1 << es) - 1)
        e = '(%s)((d_.%s[i] & 0x%xull) | ((a_.%s[i] << %d) & 0x%xull))' % (UT[es], U_, ((1 << es) - 1) & ~m, U_, sh, m); acc = True
    elif mn == 'sri':
        m = (((1 << es) - 1) >> sh) if sh < es else 0
        e = '(%s)((d_.%s[i] & 0x%xull) | (%s & 0x%xull))' % (UT[es], U_, ((1 << es) - 1) & ~m, '0' if sh >= es else '(a_.%s[i] >> %d)' % (U_, sh), m); acc = True
    elif mn == 'sqshl': e = '(%s)vqshl_s(a_.%s[i], %d, %d)' % (UT[es], S_, sh, es)
    elif mn == 'uqshl': e = '(%s)vqshl_u(a_.%s[i], %d, %d)' % (UT[es], U_, sh, es)
    elif mn == 'sqshlu': e = '(%s)vqshlu_s(a_.%s[i], %d, %d)' % (UT[es], S_, sh, es)
    else: raise Unsupported(mn)
    d = ' V128 d_ = %s;' % vd if acc else ''
    return ['{ V128 a_ = %s;%s V128 t_ = vzero(); for (int i = 0; i < %d; i++) t_.%s[i] = %s; %s }' % (srcv, d, n, U_, e, vfinish(vd, es, n))]

def vec_perm(tr, fc, a, mn, o):
    vd, es, n = vec(o[0]); vn = vec(o[1])[0]; vm = vec(o[2])[0]
    U_ = UF[es]; half = n // 2
    if mn == 'zip1': body = 'for (int i = 0; i < %d; i++) { t_.%s[2*i] = a_.%s[i]; t_.%s[2*i+1] = b_.%s[i]; }' % (half, U_, U_, U_, U_)
    elif mn == 'zip2': body = 'for (int i = 0; i < %d; i++) { t_.%s[2*i] = a_.%s[i + %d]; t_.%s[2*i+1] = b_.%s[i + %d]; }' % (half, U_, U_, half, U_, U_, half)
    elif mn == 'uzp1': body = 'for (int i = 0; i < %d; i++) { t_.%s[i] = a_.%s[2*i]; t_.%s[i + %d] = b_.%s[2*i]; }' % (half, U_, U_, U_, half, U_)
    elif mn == 'uzp2': body = 'for (int i = 0; i < %d; i++) { t_.%s[i] = a_.%s[2*i+1]; t_.%s[i + %d] = b_.%s[2*i+1]; }' % (half, U_, U_, U_, half, U_)
    elif mn == 'trn1': body = 'for (int i = 0; i < %d; i++) { t_.%s[2*i] = a_.%s[2*i]; t_.%s[2*i+1] = b_.%s[2*i]; }' % (half, U_, U_, U_, U_)
    elif mn == 'trn2': body = 'for (int i = 0; i < %d; i++) { t_.%s[2*i] = a_.%s[2*i+1]; t_.%s[2*i+1] = b_.%s[2*i+1]; }' % (half, U_, U_, U_, U_)
    else: raise Unsupported(mn)
    return ['{ V128 a_ = %s, b_ = %s; V128 t_ = vzero(); %s %s }' % (vn, vm, body, vfinish(vd, es, n))]

def vec_ext(tr, fc, a, mn, o):
    vd, es, n = vec(o[0]); vn = vec(o[1])[0]; vm = vec(o[2])[0]; idx = imm(o[3])
    nb = 16 if es * n == 128 else 8
    return ['{ V128 a_ = %s, b_ = %s; uint8_t cat_[32]; memcpy(cat_, a_.b, %d); memcpy(cat_ + %d, b_.b, %d); V128 t_ = vzero(); memcpy(t_.b, cat_ + %d, %d); %s = t_; }' % (
        vn, vm, nb, nb, nb, idx, nb, vd)]

def vec_tbl(tr, fc, a, mn, o):
    vd, es, n = vec(o[0]); regs, _, _, _ = vlist(o[1]); vm = vec(o[2])[0]
    nt = len(regs)
    fill = ' '.join('memcpy(tab_ + %d, %s.b, 16);' % (16 * i, r) for i, r in enumerate(regs))
    other = 'd_.b[i]' if mn == 'tbx' else '0'
    return ['{ uint8_t tab_[64]; %s V128 ix_ = %s, d_ = %s; V128 t_ = vzero(); for (int i = 0; i < %d; i++) t_.b[i] = ix_.b[i] < %d ? tab_[ix_.b[i]] : %s; %s }' % (
        fill, vm, vd, n, 16 * nt, other, vfinish(vd, 8, n))]

def vec_dup(tr, fc, a, mn, o):
    if is_fpr(o[0]):  # dup s0, v1.s[1]
        vd, w = fpr(o[0]); vs, es, i = vel(o[1])
        return ['{ V128 t_ = vzero(); t_.%s[0] = %s.%s[%d]; %s = t_; }' % (UF[es], vs, UF[es], i, vd)]
    vd, es, n = vec(o[0])
    if is_gpr(o[1]): v = '(%s)%s' % (UT[es], rd64(o[1]))
    else:
        vs, es2, i = vel(o[1]); v = '%s.%s[%d]' % (vs, UF[es2], i)
    return ['{ %s x_ = %s; V128 t_ = vzero(); for (int i = 0; i < %d; i++) t_.%s[i] = x_; %s }' % (UT[es], v, n, UF[es], vfinish(vd, es, n))]

def vec_movi(tr, fc, a, mn, o):
    if is_fpr(o[0]):  # movi d0, #0xff00ff...
        vd, w = fpr(o[0]); return ['%s = vU64(0x%xull);' % (vd, imm(o[1]) & ((1 << 64) - 1))]
    vd, es, n = vec(o[0]); v = imm(o[1])
    if len(o) > 2:
        k, amt = o[2].split(); amt = imm(amt)
        if k == 'lsl': v <<= amt
        elif k == 'msl': v = (v << amt) | ((1 << amt) - 1)
        else: raise Unsupported('movi ' + k)
    if mn == 'mvni': v = ~v
    v &= (1 << es) - 1
    return ['{ V128 t_ = vzero(); for (int i = 0; i < %d; i++) t_.%s[i] = 0x%xull; %s }' % (n, UF[es], v, vfinish(vd, es, n))]

def vec_ins(tr, fc, a, mn, o):
    return Translator.i_mov(tr, fc, a, o)

def vec_umov(tr, fc, a, mn, o):
    vs, es, i = vel(o[1])
    if mn == 'smov':
        w = width(o[0]); return [wr(o[0], '(%s)(%s)%s.%s[%d]' % (U(w), S(w), vs, SF[es], i))]
    return [wr(o[0], '%s.%s[%d]' % (vs, UF[es], i))]

def vec_reduce(tr, fc, a, mn, o):
    """addv, umaxv, uminv, smaxv, sminv, uaddlv, saddlv, fmaxv, fminv, fmaxnmv, fminnmv, faddp(scalar), addp(scalar d), fmaxp/fminp scalar"""
    vd, w = fpr(o[0])
    if mn in ('faddp', 'fmaxp', 'fminp', 'fmaxnmp', 'fminnmp', 'addp'):
        _, es, n = vec(o[1]); vs = vec(o[1])[0]
        if mn == 'addp': return ['%s = vU64(%s.d[0] + %s.d[1]);' % (vd, vs, vs)]
        fn = {'faddp': 'fadd', 'fmaxp': 'fmax', 'fminp': 'fmin', 'fmaxnmp': 'fmaxnm', 'fminnmp': 'fminnm'}[mn]
        t = 'f' if es == 32 else 'd'
        return ['%s = %s(%s_%s(%s.%s[0], %s.%s[1]));' % (vd, 'vS' if es == 32 else 'vD', fn, t, vs, FF[es], vs, FF[es])]
    vs, es, n = vec(o[1])
    if mn in ('fmaxv', 'fminv', 'fmaxnmv', 'fminnmv'):
        fn = mn[:-1]; t = 'f'
        # pairwise tree as in the Arm ARM (Reduce): ((a0 op a1) op (a2 op a3))
        if n == 4: e = '%s_f(%s_f(a_.f[0], a_.f[1]), %s_f(a_.f[2], a_.f[3]))' % (fn, fn, fn)
        else: e = '%s_f(a_.f[0], a_.f[1])' % fn
        return ['{ V128 a_ = %s; %s = vS(%s); }' % (vs, vd, e)]
    U_, S_ = UF[es], SF[es]
    if mn == 'addv': init, step, T, fld = '0', 'r_ += a_.%s[i];' % U_, UT[es], U_
    elif mn == 'umaxv': init, step, T, fld = 'a_.%s[0]' % U_, 'if (a_.%s[i] > r_) r_ = a_.%s[i];' % (U_, U_), UT[es], U_
    elif mn == 'uminv': init, step, T, fld = 'a_.%s[0]' % U_, 'if (a_.%s[i] < r_) r_ = a_.%s[i];' % (U_, U_), UT[es], U_
    elif mn == 'smaxv': init, step, T, fld = 'a_.%s[0]' % S_, 'if (a_.%s[i] > r_) r_ = a_.%s[i];' % (S_, S_), ST[es], U_
    elif mn == 'sminv': init, step, T, fld = 'a_.%s[0]' % S_, 'if (a_.%s[i] < r_) r_ = a_.%s[i];' % (S_, S_), ST[es], U_
    elif mn == 'uaddlv': init, step, T, fld = '0', 'r_ += a_.%s[i];' % U_, UT[es * 2], UF[es * 2]
    elif mn == 'saddlv': init, step, T, fld = '0', 'r_ += a_.%s[i];' % S_, ST[es * 2], UF[es * 2]
    else: raise Unsupported(mn)
    first = 1 if init != '0' else 0
    return ['{ V128 a_ = %s; %s r_ = %s; for (int i = %d; i < %d; i++) %s V128 t_ = vzero(); t_.%s[0] = (%s)r_; %s = t_; }' % (
        vs, T, init, first, n, step, fld, UT[w], vd)]

def vec_pairwise(tr, fc, a, mn, o):
    if is_fpr(o[0]): return vec_reduce(tr, fc, a, mn, o)
    vd, es, n = vec(o[0]); vn = vec(o[1])[0]; vm = vec(o[2])[0]
    half = n // 2
    if mn == 'addp': op = lambda x, y: '%s + %s' % (x, y); fld = UF[es]; T = UT[es]
    elif mn in ('umaxp', 'uminp'):
        c = '>' if 'max' in mn else '<'; op = lambda x, y: '(%s %s %s ? %s : %s)' % (x, c, y, x, y); fld = UF[es]; T = UT[es]
    elif mn in ('smaxp', 'sminp'):
        c = '>' if 'max' in mn else '<'; op = lambda x, y: '(%s %s %s ? %s : %s)' % (x, c, y, x, y); fld = SF[es]; T = ST[es]
    elif mn in ('faddp', 'fmaxp', 'fminp', 'fmaxnmp', 'fminnmp'):
        fn = {'faddp': 'fadd', 'fmaxp': 'fmax', 'fminp': 'fmin', 'fmaxnmp': 'fmaxnm', 'fminnmp': 'fminnm'}[mn]
        t = 'f' if es == 32 else 'd'
        op = lambda x, y: '%s_%s(%s, %s)' % (fn, t, x, y); fld = FF[es]; T = 'float' if es == 32 else 'double'
    else: raise Unsupported(mn)
    body = 'for (int i = 0; i < %d; i++) { t_.%s[i] = (%s)(%s); t_.%s[i + %d] = (%s)(%s); }' % (
        half, fld, T, op('a_.%s[2*i]' % fld, 'a_.%s[2*i+1]' % fld), fld, half, T, op('b_.%s[2*i]' % fld, 'b_.%s[2*i+1]' % fld))
    return ['{ V128 a_ = %s, b_ = %s; V128 t_ = vzero(); %s %s }' % (vn, vm, body, vfinish(vd, es, n))]

def vec_addlp(tr, fc, a, mn, o):
    vd, des, n = vec(o[0]); vn = vec(o[1])[0]; ses = des // 2
    sgn = mn[0] == 's'; F = SF[ses] if sgn else UF[ses]
    acc = 'd_.%s[i] + ' % UF[des] if mn in ('uadalp', 'sadalp') else ''
    return ['{ V128 a_ = %s, d_ = %s; V128 t_ = vzero(); for (int i = 0; i < %d; i++) t_.%s[i] = (%s)(%s(%s)a_.%s[2*i] + (%s)a_.%s[2*i+1]); %s }' % (
        vn, vd, n, UF[des], UT[des], acc, ST[des] if sgn else UT[des], F, ST[des] if sgn else UT[des], F, vfinish(vd, des, n))]

def vec_fcvtlong(tr, fc, a, mn, o):
    vd, des, n = vec(o[0]); vn = vec(o[1])[0]
    two = mn.endswith('2')
    if mn.startswith('fcvtl'):
        off = n if two else 0
        if des == 64: e = 'fcvt_f_d(a_.f[i + %d])' % off; f = 'fd'
        else: e = 'h2f(a_.h[i + %d])' % off; f = 'f'
        return ['{ V128 a_ = %s; V128 t_ = vzero(); for (int i = 0; i < %d; i++) t_.%s[i] = %s; %s = t_; }' % (vn, n, f, e, vd)]
    # fcvtn / fcvtn2 / fcvtxn
    _, ses, sn = vec(o[1])
    if ses == 64: e = 'fcvt_d_f(a_.fd[i])'; f = 'f'
    else: e = 'f2h(a_.f[i])'; f = 'h'
    if mn.startswith('fcvtxn'): raise Unsupported('fcvtxn')
    if two:
        return ['{ V128 a_ = %s; V128 t_ = %s; for (int i = 0; i < %d; i++) t_.%s[i + %d] = %s; %s = t_; }' % (vn, vd, sn, f, sn, e, vd)]
    return ['{ V128 a_ = %s; V128 t_ = vzero(); for (int i = 0; i < %d; i++) t_.%s[i] = %s; %s = t_; }' % (vn, sn, f, e, vd)]

# ---- structured loads/stores ----
def vec_ldst(tr, fc, a, mn, o):
    """ld1/st1 (1-4 regs, or single lane), ld2/ld3/ld4/st2/st3/st4 (interleaved), ld1r..ld4r"""
    m = re.match(r'^(ld|st)([1-4])(r?)$', mn)
    if not m: raise Unsupported(mn)
    load = m.group(1) == 'ld'; k = int(m.group(2)); rep = m.group(3) == 'r'
    t = o[0].strip()
    # lane form: { v0.s }[1]
    lane = None
    lm = re.match(r'^(\{.*\})\[(\d+)\]$', t)
    if lm:
        t = lm.group(1); lane = int(lm.group(2))
        inner = t[1:-1]
        regs = []
        for p in inner.split(','):
            p = p.strip(); mm = re.match(r'^v(\d+)\.([bhsd])$', p)
            if not mm: raise Unsupported('lane list')
            regs.append('V%d' % int(mm.group(1))); es = {'b': 8, 'h': 16, 's': 32, 'd': 64}[mm.group(2)]
        n = None
    else:
        regs, es, n, _ = vlist(t)
    ea, wb, _ = tr.addr(o, 1)
    U_ = UF[es]; eb = es // 8
    # post-increment by register count for "#imm" handled by addr(); register post-inc handled too
    lines = ['{ uint64_t ea_ = %s;' % ea]
    if lane is not None:
        for j, r in enumerate(regs):
            if load: lines.append('%s.%s[%d] = ld%d(ea_ + %d);' % (r, U_, lane, es, j * eb))
            else: lines.append('st%d(ea_ + %d, %s.%s[%d]);' % (es, j * eb, r, U_, lane))
    elif rep:
        for j, r in enumerate(regs):
            lines.append('{ %s x_ = ld%d(ea_ + %d); V128 t_ = vzero(); for (int i = 0; i < %d; i++) t_.%s[i] = x_; %s = t_; }' % (UT[es], es, j * eb, n, U_, r))
    elif k == 1:
        nb = es * n // 8
        for j, r in enumerate(regs):
            if load: lines.append('{ V128 t_ = vzero(); memcpy(t_.b, HP(ea_ + %d), %d); %s = t_; }' % (j * nb, nb, r))
            else: lines.append('memcpy(HP(ea_ + %d), %s.b, %d);' % (j * nb, r, nb))
    else:
        if len(regs) != k: raise Unsupported('ldN count')
        if load:
            lines.append('V128 %s;' % ', '.join('u%d_ = vzero()' % j for j in range(k)))
            lines.append('for (int i = 0; i < %d; i++) { %s }' % (n, ' '.join('u%d_.%s[i] = ld%d(ea_ + (i * %d + %d) * %d);' % (j, U_, es, k, j, eb) for j in range(k))))
            lines.append(' '.join('%s = u%d_;' % (r, j) for j, r in enumerate(regs)))
        else:
            lines.append('V128 %s;' % ', '.join('u%d_ = %s' % (j, r) for j, r in enumerate(regs)))
            lines.append('for (int i = 0; i < %d; i++) { %s }' % (n, ' '.join('st%d(ea_ + (i * %d + %d) * %d, u%d_.%s[i]);' % (es, k, j, eb, j, U_) for j in range(k))))
    lines.append(wb + ' }')
    return [' '.join(lines)]

# ---- LSE atomics ----
LSE_RE = re.compile(r'^(ld|st)(add|clr|eor|set|smax|smin|umax|umin)(a|l|al)?(b|h)?$')
def lse_rmw(tr, fc, a, mn, o):
    m = LSE_RE.match(mn)
    if not m: raise Unsupported(mn)
    store_only = m.group(1) == 'st'; op = m.group(2); sz = {'b': 8, 'h': 16}.get(m.group(4) or '', None)
    if store_only:
        src, dst, memi = o[0], None, 1
    else:
        src, dst, memi = o[0], o[1], 2
    if sz is None: sz = width(src)
    ea, wb, _ = tr.addr(o, memi)
    T = UT[sz]; ST_ = ST[sz]
    v = '(%s)%s' % (T, rd64(src))
    if op in ('add', 'clr', 'eor', 'set'):
        fn = {'add': '__atomic_fetch_add', 'clr': '__atomic_fetch_and', 'eor': '__atomic_fetch_xor', 'set': '__atomic_fetch_or'}[op]
        arg = '(%s)~%s' % (T, v) if op == 'clr' else v
        e = '%s((%s *)HP(ea_), %s, __ATOMIC_SEQ_CST)' % (fn, T, arg)
    else:
        sg = op[0] == 's'; cmpT = ST_ if sg else T; c = '>' if 'max' in op else '<'
        e = '({ %s *p_ = (%s *)HP(ea_); %s o_ = __atomic_load_n(p_, __ATOMIC_RELAXED), n_; do { n_ = ((%s)%s %s (%s)o_) ? %s : o_; } while (!__atomic_compare_exchange_n(p_, &o_, n_, 1, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)); o_; })' % (
            T, T, T, cmpT, v, c, cmpT, v)
    if dst is None: return ['{ uint64_t ea_ = %s; (void)%s; }' % (ea, e)]
    return ['{ uint64_t ea_ = %s; %s }' % (ea, wr(dst, e))]

def lse_swp(tr, fc, a, mn, o):
    m = re.match(r'^swp(a|l|al)?(b|h)?$', mn)
    if not m: raise Unsupported(mn)
    sz = {'b': 8, 'h': 16}.get(m.group(2) or '', None) or width(o[0])
    ea, wb, _ = tr.addr(o, 2); T = UT[sz]
    return ['{ uint64_t ea_ = %s; %s }' % (ea, wr(o[1], '__atomic_exchange_n((%s *)HP(ea_), (%s)%s, __ATOMIC_SEQ_CST)' % (T, T, rd64(o[0]))))]

def lse_cas(tr, fc, a, mn, o):
    m = re.match(r'^cas(a|l|al)?(b|h)?$', mn)
    if not m: raise Unsupported(mn)
    sz = {'b': 8, 'h': 16}.get(m.group(2) or '', None) or width(o[0])
    ea, wb, _ = tr.addr(o, 2); T = UT[sz]
    return ['{ uint64_t ea_ = %s; %s e_ = (%s)%s; __atomic_compare_exchange_n((%s *)HP(ea_), &e_, (%s)%s, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); %s }' % (
        ea, T, T, rd64(o[0]), T, T, rd64(o[1]), wr(o[0], 'e_'))]

# ---- crypto ----
def crypto(tr, fc, a, mn, o):
    if mn in ('aese', 'aesd'):
        vd = vec(o[0])[0]; vn = vec(o[1])[0]
        return ['{ V128 t_; t_.q = %s.q ^ %s.q; aes_sub_shift(&t_, %d); %s = t_; }' % (vd, vn, 1 if mn == 'aesd' else 0, vd)]
    if mn in ('aesmc', 'aesimc'):
        vd = vec(o[0])[0]; vn = vec(o[1])[0]
        return ['{ V128 t_ = %s; aes_mix(&t_, %d); %s = t_; }' % (vn, 1 if mn == 'aesimc' else 0, vd)]
    if mn in ('pmull', 'pmull2'):
        vd, des, n = vec(o[0]); vn = vec(o[1])[0]; vm = vec(o[2])[0]; hi = 1 if mn == 'pmull2' else 0
        if des == 128:
            return ['{ uint64_t h_; uint64_t l_ = pmull64(%s.d[%d], %s.d[%d], &h_); V128 t_; t_.d[0] = l_; t_.d[1] = h_; %s = t_; }' % (vn, hi, vm, hi, vd)]
        return ['{ V128 a_ = %s, b_ = %s; V128 t_ = vzero(); for (int i = 0; i < 8; i++) { uint64_t h_; t_.h[i] = (uint16_t)pmull64(a_.b[i + %d], b_.b[i + %d], &h_); } %s = t_; }' % (vn, vm, 8 * hi, 8 * hi, vd)]
    if mn in ('sha256h', 'sha256h2'):
        vd, _ = fpr(o[0]); vn, _ = fpr(o[1]); vm = vec(o[2])[0]
        return ['%s = sha256h(%s, %s, %s, %d);' % (vd, vd, vn, vm, 1 if mn.endswith('2') else 0)] if mn == 'sha256h' else \
               ['%s = sha256h(%s, %s, %s, 1);' % (vd, vn, vd, vm)]
    if mn == 'sha256su0': vd = vec(o[0])[0]; vn = vec(o[1])[0]; return ['%s = sha256su0(%s, %s);' % (vd, vd, vn)]
    if mn == 'sha256su1': vd = vec(o[0])[0]; vn = vec(o[1])[0]; vm = vec(o[2])[0]; return ['%s = sha256su1(%s, %s, %s);' % (vd, vd, vn, vm)]
    if mn in ('sha1c', 'sha1p', 'sha1m'):
        vd, _ = fpr(o[0]); vn, _ = fpr(o[1]); vm = vec(o[2])[0]
        return ['%s = sha1op(%s, %s.s[0], %s, %d);' % (vd, vd, vn, vm, {'sha1c': 0, 'sha1p': 1, 'sha1m': 2}[mn])]
    if mn == 'sha1h': vd, _ = fpr(o[0]); vn, _ = fpr(o[1]); return ['%s = vU32(ror32(%s.s[0], 2));' % (vd, vn)]
    if mn == 'sha1su0': vd = vec(o[0])[0]; vn = vec(o[1])[0]; vm = vec(o[2])[0]; return ['%s = sha1su0(%s, %s, %s);' % (vd, vd, vn, vm)]
    if mn == 'sha1su1': vd = vec(o[0])[0]; vn = vec(o[1])[0]; return ['%s = sha1su1(%s, %s);' % (vd, vd, vn)]
    if mn in ('sha512h', 'sha512h2'):
        vd, _ = fpr(o[0]); vn, _ = fpr(o[1]); vm = vec(o[2])[0]
        return ['%s = %s(%s, %s, %s);' % (vd, mn, vd, vn, vm)]
    if mn == 'sha512su0': vd = vec(o[0])[0]; vn = vec(o[1])[0]; return ['%s = sha512su0(%s, %s);' % (vd, vd, vn)]
    if mn == 'sha512su1': vd = vec(o[0])[0]; vn = vec(o[1])[0]; vm = vec(o[2])[0]; return ['%s = sha512su1(%s, %s, %s);' % (vd, vd, vn, vm)]
    if mn.startswith('crc32'):
        cast = mn.startswith('crc32c'); suf = mn[-1]
        nb = {'b': 1, 'h': 2, 'w': 4, 'x': 8}[suf]
        return [wr(o[0], 'crc32_upd(%s, %s, %d, %d)' % (rd(o[1]), rd64(o[2]), nb, 1 if cast else 0))]
    if mn in ('eor3', 'bcax', 'xar', 'rax1'):
        vd = vec(o[0])[0]; vn = vec(o[1])[0]; vm = vec(o[2])[0]
        if mn == 'eor3': return ['{ V128 t_; t_.q = %s.q ^ %s.q ^ %s.q; %s = t_; }' % (vn, vm, vec(o[3])[0], vd)]
        if mn == 'bcax': return ['{ V128 t_; t_.q = %s.q ^ (%s.q & ~%s.q); %s = t_; }' % (vn, vm, vec(o[3])[0], vd)]
        if mn == 'xar': return ['{ V128 t_; t_.d[0] = ror64(%s.d[0] ^ %s.d[0], %d); t_.d[1] = ror64(%s.d[1] ^ %s.d[1], %d); %s = t_; }' % (vn, vm, imm(o[3]), vn, vm, imm(o[3]), vd)]
        if mn == 'rax1': return ['{ V128 t_; t_.d[0] = %s.d[0] ^ ror64(%s.d[0], 63); t_.d[1] = %s.d[1] ^ ror64(%s.d[1], 63); %s = t_; }' % (vn, vm, vn, vm, vd)]
    raise Unsupported(mn)

def vec_scalar_add(tr, fc, a, mn, o):
    return scalar_int_bin(o, '+' if mn == 'add' else '-')

GENERIC = {}
for _m in ['uaba', 'saba', 'umax', 'umin', 'smax', 'smin', 'uabd', 'sabd', 'urhadd', 'uhadd', 'srhadd', 'shadd', 'uhsub', 'shsub',
           'uqadd', 'uqsub', 'sqadd', 'sqsub', 'mla', 'mls', 'ushl', 'sshl', 'urshl', 'srshl', 'sqdmulh', 'sqrdmulh', 'pmul']:
    GENERIC[_m] = lambda tr, fc, a, mn, o: vec_bin(tr, fc, a, mn, o) if not (mn in ('ushl', 'sshl', 'urshl', 'srshl', 'uqshl', 'sqshl') and is_fpr(o[0])) else scalar_shift_reg(tr, fc, a, mn, o)
for _m in ['uqshl', 'sqshl']:
    GENERIC[_m] = lambda tr, fc, a, mn, o: vec_shift_imm(tr, fc, a, mn, o) if is_imm(o[2]) else vec_bin(tr, fc, a, mn, o)
for _m in ['cmeq', 'cmhi', 'cmhs', 'cmgt', 'cmge', 'cmtst', 'cmle', 'cmlt', 'fcmeq', 'fcmge', 'fcmgt', 'fcmle', 'fcmlt', 'facge', 'facgt']:
    GENERIC[_m] = vec_cmp
for _m in ['abs', 'cnt', 'sqabs', 'sqneg']:
    GENERIC[_m] = lambda tr, fc, a, mn, o: vec_un(tr, fc, a, mn, o) if is_vec(o[0]) else scalar_un(tr, fc, a, mn, o)
GENERIC['not'] = lambda tr, fc, a, mn, o: vec_un(tr, fc, a, 'not', o)
for _m in ['bsl', 'bit', 'bif']: GENERIC[_m] = vec_bsl
for _m in ['umull2', 'smull2', 'uaddl', 'saddl', 'uaddl2', 'saddl2', 'usubl', 'ssubl', 'usubl2', 'ssubl2', 'uabdl', 'sabdl', 'uabdl2', 'sabdl2',
           'umlal', 'smlal', 'umlal2', 'smlal2', 'umlsl', 'smlsl', 'umlsl2', 'smlsl2', 'uabal', 'sabal', 'uabal2', 'sabal2',
           'uaddw', 'saddw', 'uaddw2', 'saddw2', 'usubw', 'ssubw', 'usubw2', 'ssubw2', 'ushll', 'sshll', 'ushll2', 'sshll2',
           'uxtl', 'sxtl', 'uxtl2', 'sxtl2', 'shll', 'shll2']:
    GENERIC[_m] = vec_widen
for _m in ['xtn', 'xtn2', 'sqxtn', 'sqxtn2', 'uqxtn', 'uqxtn2', 'sqxtun', 'sqxtun2', 'shrn', 'shrn2', 'rshrn', 'rshrn2',
           'sqshrn', 'sqshrn2', 'uqshrn', 'uqshrn2', 'sqshrun', 'sqshrun2', 'sqrshrun', 'sqrshrun2', 'sqrshrn', 'sqrshrn2',
           'uqrshrn', 'uqrshrn2', 'addhn', 'addhn2', 'subhn', 'subhn2', 'raddhn', 'raddhn2', 'rsubhn', 'rsubhn2']:
    GENERIC[_m] = vec_narrow
for _m in ['shl', 'ushr', 'sshr', 'usra', 'ssra', 'urshr', 'srshr', 'ursra', 'srsra', 'sli', 'sri', 'sqshlu']:
    GENERIC[_m] = vec_shift_imm
for _m in ['zip1', 'zip2', 'uzp1', 'uzp2', 'trn1', 'trn2']: GENERIC[_m] = vec_perm
GENERIC['ext'] = vec_ext
GENERIC['tbl'] = vec_tbl; GENERIC['tbx'] = vec_tbl
GENERIC['dup'] = vec_dup
GENERIC['movi'] = vec_movi; GENERIC['mvni'] = vec_movi
GENERIC['ins'] = vec_ins
GENERIC['umov'] = vec_umov; GENERIC['smov'] = vec_umov
for _m in ['addv', 'umaxv', 'uminv', 'smaxv', 'sminv', 'uaddlv', 'saddlv', 'fmaxv', 'fminv', 'fmaxnmv', 'fminnmv']:
    GENERIC[_m] = vec_reduce
for _m in ['addp', 'umaxp', 'uminp', 'smaxp', 'sminp', 'faddp', 'fmaxp', 'fminp', 'fmaxnmp', 'fminnmp']:
    GENERIC[_m] = vec_pairwise
for _m in ['uaddlp', 'saddlp', 'uadalp', 'sadalp']: GENERIC[_m] = vec_addlp
for _m in ['fcvtl', 'fcvtl2', 'fcvtn', 'fcvtn2', 'fcvtxn', 'fcvtxn2']: GENERIC[_m] = vec_fcvtlong
for _m in ['ld1', 'ld2', 'ld3', 'ld4', 'st1', 'st2', 'st3', 'st4', 'ld1r', 'ld2r', 'ld3r', 'ld4r']: GENERIC[_m] = vec_ldst
for _op in ['add', 'clr', 'eor', 'set', 'smax', 'smin', 'umax', 'umin']:
    for _o in ['', 'a', 'l', 'al']:
        for _s in ['', 'b', 'h']:
            GENERIC['ld%s%s%s' % (_op, _o, _s)] = lse_rmw
            if _o in ('', 'l'): GENERIC['st%s%s%s' % (_op, _o, _s)] = lse_rmw
for _o in ['', 'a', 'l', 'al']:
    for _s in ['', 'b', 'h']:
        GENERIC['swp%s%s' % (_o, _s)] = lse_swp
        GENERIC['cas%s%s' % (_o, _s)] = lse_cas
for _m in ['aese', 'aesd', 'aesmc', 'aesimc', 'pmull', 'pmull2', 'sha256h', 'sha256h2', 'sha256su0', 'sha256su1',
           'sha1c', 'sha1p', 'sha1m', 'sha1h', 'sha1su0', 'sha1su1', 'sha512h', 'sha512h2', 'sha512su0', 'sha512su1',
           'crc32b', 'crc32h', 'crc32w', 'crc32x', 'crc32cb', 'crc32ch', 'crc32cw', 'crc32cx', 'eor3', 'bcax', 'xar', 'rax1']:
    GENERIC[_m] = crypto
for _m in ['fcvtzs', 'fcvtzu', 'scvtf', 'ucvtf']:
    pass

def scalar_un(tr, fc, a, mn, o):
    vd, w = fpr(o[0]); vs, _ = fpr(o[1])
    if w != 64: raise Unsupported('scalar un width')
    if mn == 'abs': return ['%s = vU64((int64_t)%s.d[0] < 0 ? 0 - %s.d[0] : %s.d[0]);' % (vd, vs, vs, vs)]
    raise Unsupported(mn)

def scalar_shift_reg(tr, fc, a, mn, o):
    vd, w = fpr(o[0]); vn, _ = fpr(o[1]); vm, _ = fpr(o[2])
    if w != 64: raise Unsupported('scalar shift reg width')
    fn = {'ushl': 'vshl_u', 'sshl': 'vshl_s', 'urshl': 'vrshl_u', 'srshl': 'vrshl_s'}[mn]
    cast = '(int64_t)' if mn[0] == 's' else ''
    return ['%s = vU64((uint64_t)%s(%s%s.d[0], (int8_t)%s.b[0], 64));' % (vd, fn, cast, vn, vm)]

# --------------------------------------------------------------------------------------
# file emission
# --------------------------------------------------------------------------------------
REG_RE = re.compile(r'\b([xw])(\d{1,2})\b')
VREG_RE = re.compile(r'\b(?:[bhsdqv])(\d{1,2})\b')

def regs_used(insns):
    xs, vs = set(), set(); sp = False
    for a, mn, ops in insns:
        for m in REG_RE.finditer(ops):
            n = int(m.group(2))
            if n <= 30: xs.add(n)
        for m in VREG_RE.finditer(ops):
            n = int(m.group(1))
            if n < 32: vs.add(n)
        if 'sp' in ops: sp = True
        if mn in ('bl', 'blr', 'blraa', 'blrab'): xs.add(30)
        # register ranges { v0.4s - v3.4s }
        rm = re.search(r'v(\d+)\.\w+ - v(\d+)', ops)
        if rm:
            x, y = int(rm.group(1)), int(rm.group(2))
            i = x
            while True:
                vs.add(i)
                if i == y: break
                i = (i + 1) % 32
    return sorted(xs), sorted(vs), sp

class EncFunc:
    unsupported = (); unsup_reachable = 0; reach = None

# Extensions this game is not built for (FP8, BF16, SME, MTE, ...). Newer disassemblers decode some
# encrypted words as these instead of <unknown>, so they mark noise exactly like an undecodable word.
_NEWER_EXT = set('''fdot bfdot bfmmla bfmlalb bfmlalt bfcvt bfcvtn bfcvtn2 fmmla luti2 luti4 fscale famax famin
    f1cvtl f1cvtl2 f2cvtl f2cvtl2 bf1cvtl bf1cvtl2 bf2cvtl bf2cvtl2 fmlalb fmlalt fmlallbb fmlallbt fmlalltb fmlalltt
    smstart smstop irg gmi addg subg stg stzg st2g stz2g ldg ldgm stgm stzgm stgp subp subps'''.split())

_SVE_RE = re.compile(r'\bz\d+(\.[bhsdq])?\b|\bp\d+(/[zm])?\b')

def _noise(tr, mn, ops):
    if mn == '<unknown>' or mn in _NEWER_EXT: return True
    if mn == 'udf' and ops.strip() not in ('#0', '#0x0'): return True
    if _SVE_RE.search(ops): return True
    if mn in ('b', 'bl'):
        try: t = int(ops.split()[0], 16)
        except (ValueError, IndexError): return False
        if not (tr.code_lo <= t < tr.code_hi): return True
    return False

def looks_encrypted(tr, start, insns):
    """True when a function's bytes cannot be real code for this game: undecodable words, SVE or other
    extensions the game does not use, udf with a non-zero immediate, or a direct branch that leaves the code.

    Hand-written assembly (OpenSSL's ARMv8 AES/GHASH routines) keeps constant tables after its last `ret`; those
    decode as noise but never run. So when all noise is unreachable from the function's entries, the function counts
    as real code - but only if what does run is plausible: every direct branch out of the function lands on a
    function start with unwind info or on an import stub, no `udf` is reached, and it is more than a lone `ret`.
    (Noise inside the protector's encrypted regions can mimic a short path to an exit; that test rejects it.)"""
    if not any(_noise(tr, mn, ops) for _, mn, ops in insns): return False
    reach = tr.reachable(start, insns, [start] + sorted(tr.extra_entries.get(start, ())))
    if reach is None: return True                       # indirect jump: cannot tell what runs
    path = [(a, mn, ops) for a, mn, ops in insns if a in reach]
    if any(_noise(tr, mn, ops) for _, mn, ops in path): return True
    if len(path) <= 1: return True                      # a lone ret / branch in front of noise
    end = max(a for a, _, _ in insns) + 4
    for a, mn, ops in path:
        if mn == 'udf': return True
        if mn == 'b' or mn == 'bl' or mn.startswith('b.') or mn in ('cbz', 'cbnz', 'tbz', 'tbnz'):
            try: t = int(ops.split(',')[-1].strip().split(' ')[0], 16)
            except ValueError: continue
            if start <= t < end: continue
            if t not in tr.fde_starts and t not in tr.plt: return True
    return False

# ---- call-set analysis (see Translator.call_set) ----
# Imports whose host shims only read their arguments and write results (never call back into guest code): a call to one
# touches at most the argument/result and caller-saved registers below.
LEAF_IMPORTS = set('''memcpy memmove memset memcmp memchr strlen strnlen strcmp strncmp strchr strrchr strcpy strncpy strcat strncat
strstr strcasecmp strncasecmp strtol strtoul strtoll strtoull strtof strtod atoi atol atof tolower toupper
sinf cosf tanf asinf acosf atanf atan2f sinhf coshf tanhf expf exp2f expm1f logf log2f log10f log1pf powf sqrtf fmodf
floorf ceilf roundf truncf lroundf lrintf rintf fabsf hypotf cbrtf fmaxf fminf ldexpf frexpf modff sincosf
sin cos tan asin acos atan atan2 sinh cosh tanh exp exp2 expm1 log log2 log10 log1p pow sqrt fmod floor ceil round trunc
lround lrint rint fabs hypot cbrt fmax fmin ldexp frexp modf sincos
malloc free calloc realloc posix_memalign memalign aligned_alloc malloc_usable_size
pthread_mutex_lock pthread_mutex_unlock pthread_mutex_trylock pthread_getspecific pthread_setspecific pthread_self
__errno clock_gettime gettimeofday'''.split())
LEAF_IMPORT_MASK = ((1 << 19) - 1) | (1 << 29) | (1 << 30) | (((1 << 8) - 1) << 32) | (((1 << 16) - 1) << 48)   # x0-x18 x29 x30 v0-v7 v16-v31
CALLSET_ALL_MN = ('br', 'braa', 'brab', 'braaz', 'brabz', 'blr', 'blraa', 'blrab', 'blraaz', 'blrabz',
                  'svc', 'hvc', 'smc', 'brk', 'udf', 'hlt')

def callset_summary(tr, start, end, insns):
    """(mask or -1, [direct call/jump targets: function starts]) for one function"""
    entries = [start] + sorted(tr.extra_entries.get(start, ()))
    if any(e in getattr(tr, 'hooks', ()) for e in entries): return -1, []
    if not insns or looks_encrypted(tr, start, insns): return -1, []
    xs, vs, _ = regs_used(insns)
    m = 0
    for n in xs: m |= 1 << n
    for n in vs: m |= 1 << (32 + n)
    addrs = set(a for a, _, _ in insns)
    edges = set()
    for a, mn, ops in insns:
        if mn in CALLSET_ALL_MN: return -1, []
        if mn == 'bl' or mn == 'b' or mn.startswith('b.') or mn.startswith('bc.') or mn in ('cbz', 'cbnz', 'tbz', 'tbnz'):
            try: t = label_addr(split_ops(ops)[-1])
            except Exception: return -1, []
            if mn != 'bl' and start <= t < end and t in addrs: continue          # a goto inside the function
            if t in tr.plt:
                if tr.plt[t] in LEAF_IMPORTS: m |= LEAF_IMPORT_MASK; continue
                return -1, []
            k = t if t in tr.fstarts else tr.entry_owner.get(t)
            if k is None: return -1, []
            if k != start: edges.add(k)
    # running off the end of the function continues in the code that follows (emit_function's tail call to `end`)
    last = insns[-1][1]
    if last not in ('ret', 'retaa', 'retab', 'b', 'br', 'braa', 'brab', 'braaz', 'brabz', 'udf', 'hlt', 'brk'):
        k = end if end in tr.fstarts else tr.entry_owner.get(end)
        if k is None: return -1, []
        if k != start: edges.add(k)
    return m, sorted(edges)

INLINE_MAX = int(os.environ.get('WZM_INLINE_MAX', '20'))       # leaf size limit in instructions (0 = no inlining)
INLINE_CALLER_MAX = 4000                                         # callers above this keep plain calls (compile time)
INLINE_BAD_MN = set(CALLSET_ALL_MN) | {'bl', 'mrs', 'msr', 'ldxr', 'ldaxr', 'stxr', 'stlxr', 'ldxp', 'ldaxp', 'stxp', 'stlxp',
                                     'ldxrb', 'ldxrh', 'ldaxrb', 'ldaxrh', 'stxrb', 'stxrh', 'stlxrb', 'stlxrh', 'clrex'}

# Write-back of written registers only: a register a function never writes keeps the value it was loaded with at entry,
# and every reload after a call reads it back from c->x, so the host local and c->x stay equal - storing it again (at a
# call or the return) changes nothing. Writes are found in the emitted C (assignments to R<n> / V<n> / SP), not counting
# the reloads themselves. WZM_WRITTEN_ONLY=0: store everything as before.
WRITTEN_ONLY = os.environ.get('WZM_WRITTEN_ONLY', '1') != '0'
# Guest registers in host registers across calls: each translated function's Ctx pointer is declared restrict. Guest
# memory is reached only through addresses computed from guest values (never through c), and every call that can
# change the Ctx gets c passed, so the guest register file c->x / c->v / c->sp is private to the function's c. With
# that, once a call is inlined (in the file or by ThinLTO), the compiler keeps the argument and result registers in
# host registers instead of storing them to c->x and loading them back across guest memory accesses.
# WZM_RESTRICT=0: plain Ctx *c.
RESTRICT = '__restrict ' if os.environ.get('WZM_RESTRICT', '1') != '0' else ''
_RELOAD_RE = re.compile(r'\bR(\d+) = c->x\[\1\];|\bV(\d+) = c->v\[\2\];|\bSP = c->sp;|@@ST[^@]*@@')
_WRITE_RE = re.compile(r'\b(R|V)(\d+)(?:\.[a-z0-9]+\[[^\]]*\])?\s*=(?!=)|\bSP\s*=(?!=)|&(R|V)(\d+)\b|&SP\b')
def written_regs(body):
    xs, vs, sp = set(), set(), False
    for _, lines in body:
        for l in lines:
            t = _RELOAD_RE.sub('', l)
            for m in _WRITE_RE.finditer(t):
                k = m.group(1) or m.group(3); n = m.group(2) or m.group(4)
                if k is None: sp = True
                elif k == 'R': xs.add(int(n))
                else: vs.add(int(n))
    return xs, vs, sp
_ST_RE = re.compile(r'@@ST([0-9,]*)\|([0-9,]*)@@')

def leaf_inlineable(tr, start, end, insns, summ):
    """True for a function whose code can be copied into its callers: few instructions, one entry, no hook, no calls
    or indirect/out-of-function jumps (call-set summary bounded with no edges), every branch internal, it ends in ret
    or a branch back, and it never mentions x30 (so ret returns to the caller)."""
    if INLINE_MAX <= 0 or not insns or len(insns) > INLINE_MAX: return False
    if summ[0] == -1 or summ[1]: return False
    if tr.extra_entries.get(start) or start in getattr(tr, 'hooks', ()) or start in tr.plt: return False
    sl = getattr(tr, 'sl_sites', {})
    addrs = set(a for a, _, _ in insns)
    for a, mn, ops in insns:
        if mn in INLINE_BAD_MN or a in sl: return False
        if mn == 'b' or mn.startswith('b.') or mn.startswith('bc.') or mn in ('cbz', 'cbnz', 'tbz', 'tbnz'):
            # every branch stays inside (a tail jump to a leaf import such as memcpy has no call-set edge)
            try: t = label_addr(split_ops(ops)[-1])
            except Exception: return False
            if t not in addrs: return False
        if mn in ('ret', 'retaa', 'retab') and ops.strip(): return False
        if re.search(r'\b[xw]30\b|\blr\b', ops): return False
    if insns[-1][1] not in ('ret', 'retaa', 'retab', 'b'): return False
    if insns[0][0] != start: return False
    return True

def _bl_target(ops):
    try: return label_addr(split_ops(ops)[0])
    except Exception: return -1
EMUTLS_FN = None                 # disabled for generic targets (was WZM 3.10 __emutls_get_address)
EMUTLS_FAST = False
NONLEAF_MAX = int(os.environ.get('WZM_INLINE_NONLEAF_MAX', '32'))   # small functions with calls (0 = off)
def nonleaf_candidate(tr, start, end, insns):
    """small function with calls that can be copied into callers: one entry, no hook, standard frame (x30 only saved /
    restored on the stack around its `bl`s and used by a plain ret), every other branch internal, no indirect jumps.
    Returns its direct call targets, or None. The calls must also have bounded call sets (checked after the closure),
    so nothing below them can unwind past the caller's host frame."""
    if NONLEAF_MAX <= 0 or not insns or len(insns) > NONLEAF_MAX: return None
    if tr.extra_entries.get(start) or start in getattr(tr, 'hooks', ()) or start in tr.plt: return None
    if insns[0][0] != start or insns[-1][1] not in ('ret', 'b'): return None
    sl = getattr(tr, 'sl_sites', {}); addrs = set(a for a, _, _ in insns); calls = []
    for a, mn, ops in insns:
        if mn in INLINE_BAD_MN and mn != 'bl': return None
        if a in sl: return None
        if mn == 'bl':
            try: t = label_addr(split_ops(ops)[0])
            except Exception: return None
            if t in tr.plt or t == start: return None
            calls.append(t); continue
        if mn == 'b' or mn.startswith('b.') or mn.startswith('bc.') or mn in ('cbz', 'cbnz', 'tbz', 'tbnz'):
            try: t = label_addr(split_ops(ops)[-1])
            except Exception: return None
            if t not in addrs: return None
        if mn in ('ret', 'retaa', 'retab') and ops.strip(): return None
        if re.search(r'\b[xw]30\b|\blr\b', ops):
            if not (mn in ('stp', 'ldp', 'str', 'ldr') and '[sp' in ops and not re.search(r'\bw30\b', ops)): return None
    return calls if calls else None

def callset_closure(summ):
    """summ: start -> (mask or -1, edges). Returns start -> transitive mask (-1 = anything). Iterative Tarjan SCC:
    a strongly connected component gets the union of its members and of everything below it."""
    index = {}; low = {}; onstack = set(); stack = []; res = {}; counter = 0
    for root in summ:
        if root in index: continue
        work = [(root, iter(summ[root][1]))]
        index[root] = low[root] = counter; counter += 1; stack.append(root); onstack.add(root)
        while work:
            v, it = work[-1]
            advanced = False
            for w in it:
                if w not in summ: continue                              # handled when the component is closed
                if w not in index:
                    index[w] = low[w] = counter; counter += 1; stack.append(w); onstack.add(w)
                    work.append((w, iter(summ[w][1]))); advanced = True; break
                elif w in onstack:
                    low[v] = min(low[v], index[w])
            if advanced: continue
            work.pop()
            if work: low[work[-1][0]] = min(low[work[-1][0]], low[v])
            if low[v] == index[v]:
                comp = []
                while True:
                    w = stack.pop(); onstack.discard(w); comp.append(w)
                    if w == v: break
                cset = set(comp); m = 0
                for u in comp:
                    mu = summ[u][0]
                    if mu == -1: m = -1; break
                    m |= mu
                    for w in summ[u][1]:
                        if w in cset: continue
                        r = res.get(w, -1) if w in summ else -1
                        if r == -1: m = -1; break
                        m |= r
                    if m == -1: break
                for u in comp: res[u] = m
    return res

def emit_function(tr, start, end, insns, out):
    have = set(a for a, _, _ in insns)
    need = [start] + sorted(tr.extra_entries.get(start, ()))
    missing = [a for a in need if a not in have]
    if missing:   # entry inside a zero-filled run: on real hardware that word is udf #0
        insns = sorted(list(insns) + [(a, 'udf', '#0') for a in missing])
    if False and looks_encrypted(tr, start, insns):
        # stored encrypted on disk: the bytes are not real code. Emit a guard that reports the call
        # instead of translating noise. A user-supplied decrypted image makes this go away on its own.
        tr.encrypted.append(start)
        for e in [start] + sorted(tr.extra_entries.get(start, ())):
            out.write('void ' + FN + '%x(Ctx *c) { rt_encrypted_call(c, IMG(0x%x), IMG(0x%x)); }\n' % (e, start, e))
        return EncFunc()
    fc, body = tr.translate_function(start, end, insns)
    if fc.has_br:
        # every br of the function is a bounded jump table whose targets are instructions of this function: dispatch
        # over those targets only. Otherwise every instruction is a possible target, the dispatch switch turns the
        # whole function into single-instruction blocks, and big ones must be compiled unoptimised (optnone_fn).
        bt = getattr(tr, 'br_targets', {}); tg = set()
        if all(b in bt for b in fc.br_sites):
            for b in fc.br_sites: tg |= bt[b][0]
            entries = fc.targets | tg | set(tr.extra_entries.get(start, ()))
            # the bound was found scanning in address order: it holds only if nothing can enter the code between the
            # range check and the br (no branch target, extra entry or table target in between)
            straight = all(bt[b][1] < b and not any(x in entries for x in fc.addrs if bt[b][1] < x <= b) for b in fc.br_sites)
            if tg and straight and all(x in fc.addrs for x in tg): fc.restricted = tg
        tr.stats['info:br-functions-%s' % ('table-dispatch' if fc.restricted is not None else 'full-dispatch')] += 1
    xs, vs = fc.xs, fc.vs   # regs_used(insns) plus the registers of inlined leaves
    extra = sorted(tr.extra_entries.get(start, ()))
    name = (FB + '%x') % start if extra else (FN + '%x') % start
    if extra:
        out.write(('static void ' + FB + '%x(Ctx *c, int entry_);\n') % start)
        out.write(('void ' + FN + '%x(Ctx *c) { ' + FB + '%x(c, 0); }\n') % (start, start))
        for i, e in enumerate(extra):
            out.write(('void ' + FN + '%x(Ctx *c) { ' + FB + '%x(c, %d); }\n') % (e, start, i + 1))
            fc.targets.add(e)
        out.write(('%sstatic void ' + FB + '%x(Ctx *' + RESTRICT + 'c, int entry_) {\n') % ('RT_OPTNONE ' if optnone_fn(fc, insns) else '', start))
    else:
        out.write(('%svoid ' + FN + '%x(Ctx *' + RESTRICT + 'c) {\n') % ('RT_OPTNONE ' if optnone_fn(fc, insns) else '', start))
    if start in getattr(tr, 'hooks', ()):
        # a hook may also answer for the function (returns non-zero: x0 already holds the result, nothing else runs)
        out.write('  if (entry_ == 0 && rt_fn_hook(c, 0x%x)) return;\n' % start if extra else '  if (rt_fn_hook(c, 0x%x)) return;\n' % start)
    decl = []
    if xs: decl.append('uint64_t %s;' % ', '.join('R%d' % n for n in xs))
    decl.append('uint64_t SP;')
    if vs: decl.append('V128 %s;' % ', '.join('V%d' % n for n in vs))
    decl.append('Flags F;')
    out.write('  ' + ' '.join(decl) + '\n')
    ld = ' '.join(['R%d = c->x[%d];' % (n, n) for n in xs] + ['SP = c->sp;'] + ['V%d = c->v[%d];' % (n, n) for n in vs] + ['LOAD_F();'])
    if WRITTEN_ONLY:
        wx, wv, wsp = written_regs(body)
        stv = ' '.join(['c->x[%d] = R%d;' % (n, n) for n in xs if n in wx] + (['c->sp = SP;'] if wsp else []) +
                       ['c->v[%d] = V%d;' % (n, n) for n in vs if n in wv] + ['SAVE_F();'])
        def st_sub(m):
            sx = [int(n) for n in m.group(1).split(',') if n]; sv = [int(n) for n in m.group(2).split(',') if n]
            return ' '.join(['c->x[%d] = R%d;' % (n, n) for n in sx if n in wx] + (['c->sp = SP;'] if wsp else []) +
                            ['c->v[%d] = V%d;' % (n, n) for n in sv if n in wv])
        body = [(a, [_ST_RE.sub(st_sub, l) for l in lines]) for a, lines in body]
        tr.stats['info:written-only-functions'] += 1
    else:
        stv = ' '.join(['c->x[%d] = R%d;' % (n, n) for n in xs] + ['c->sp = SP;'] + ['c->v[%d] = V%d;' % (n, n) for n in vs] + ['SAVE_F();'])
    # A function that never reads or writes the flags passes c->nzcv through untouched: no copy in or out
    # (identical behaviour, less work at every entry, call and return)
    if fc.uses_flags:
        out.write('#define LOAD_F() (F = flags_unpack(c->nzcv))\n#define SAVE_F() (c->nzcv = flags_pack(F))\n')
    else:
        out.write('#define LOAD_F() ((void)0)\n#define SAVE_F() ((void)0)\n')
    out.write('#define LOAD_ALL() do { %s } while (0)\n' % ld)
    out.write('#define STORE_ALL() do { %s } while (0)\n' % stv)
    out.write('  LOAD_ALL();\n')
    if fc.has_br:
        # indirect jump: dispatch to any instruction of this function, else tail call
        # one shared dispatch block per function (emitted after the body)
        out.write('  uint64_t ijt_ = 0;\n')
        out.write('#define IJUMP(t, at) do { ijt_ = (t); goto ijump_dispatch_; } while (0)\n')
        if fc.restricted is not None: fc.targets |= fc.restricted
        else:
            for a, _, _ in insns: fc.targets.add(a)
    if extra:
        out.write('  switch (entry_) { %s default: break; }\n' % ' '.join('case %d: goto L_%x;' % (i + 1, e) for i, e in enumerate(extra)))
    for a, lines in body:
        if a in fc.targets: out.write('L_%x:\n' % a)
        out.write('  /* %x */ %s\n' % (a, ' '.join(lines) if lines else ';'))
    # fallthrough off the end of the function: continue into next function
    out.write('  STORE_ALL(); %s return;\n' % (tr.callee_expr(end) or 'rt_call(c, IMG(0x%x));' % end))
    if fc.has_br and fc.restricted is not None:
        cases = ' '.join('case 0x%x: goto L_%x;' % (a, a) for a in sorted(fc.restricted))
        out.write('ijump_dispatch_:\n  switch (ijt_ - IMG(0)) { %s default: STORE_ALL(); if (ijt_ >= IMG(0x%x) && ijt_ < IMG(0x%x)) '
                  'rt_trap(c, ijt_, "indirect jump outside its jump table"); else rt_call(c, ijt_); return; }\n' % (cases, start, end))
    elif fc.has_br:
        cases = ' '.join('case 0x%x: goto L_%x;' % (a, a) for a, _, _ in insns)
        out.write('ijump_dispatch_:\n  switch (ijt_ - IMG(0)) { %s default: STORE_ALL(); rt_call(c, ijt_); return; }\n' % cases)
    out.write('#undef LOAD_ALL\n#undef STORE_ALL\n')
    if fc.has_br: out.write('#undef IJUMP\n')
    out.write('}\n\n')
    return fc

def optnone_fn(fc, insns):
    """functions the C compiler is told not to optimise: indirect-jump functions over 4000 instructions (their
    dispatch switch makes the optimiser take tens of minutes) and any function over 15000 instructions. Before the
    second rule, a few such giants made whole files time out, and the file fallback compiled hundreds of hot
    neighbours (job-worker and audio code) without optimisation."""
    return (fc.has_br and fc.restricted is None and len(insns) > 4000) or len(insns) > 15000

class ChangedOnlyWriter:
    """writes to path.new; on close replaces path only if the content differs (so unchanged files keep their timestamp)"""
    def __init__(self, path):
        self.path = path; self.f = open(path + '.new', 'w')   # platform line endings, same as the files written before
    def write(self, x): self.f.write(x)
    def close(self):
        if self.f is None: return
        self.f.close(); self.f = None
        new = self.path + '.new'
        if os.path.exists(self.path) and os.path.getsize(self.path) == os.path.getsize(new):
            with open(self.path, 'rb') as a, open(new, 'rb') as b:
                same = a.read() == b.read()
            if same: os.remove(new); return
        os.replace(new, self.path)
    def __enter__(self): return self
    def __exit__(self, *e): self.close()

def parse_args(argv=None):
    import argparse
    ap = argparse.ArgumentParser()
    ap.add_argument('elf'); ap.add_argument('dis'); ap.add_argument('outdir')
    ap.add_argument('--per-file', type=int, default=2000)
    ap.add_argument('--ins-per-file', type=int, default=120000)
    ap.add_argument('--only', help='comma list of hex function starts')
    ap.add_argument('--limit', type=int, default=0)
    ap.add_argument('--known-entries', help='file of extra entry addresses (hex, one per line) found at run time')
    ap.add_argument('--hooks', help='file of function starts (hex, one per line) that call rt_fn_hook on entry')
    ap.add_argument('--sl-sites', help='file of script-string text accesses: <hex address> <hex instruction word> <dest reg>')
    ap.add_argument('--module', type=int, default=0, help='0 = the main image (libgame.so); N > 0 = an extra library loaded '
                    'at its own base (names m<N>_f_*, table rt_fn_table_m<N>, imports through the GOT)')
    ap.add_argument('--jobs', type=int, default=0, help='translator processes (default: all CPUs; 1 = in this process)')
    return ap.parse_args(argv)

def setup(args, pre=None, quiet=False):
    """everything before code generation: ELF model, function list, extra entry points, translator state.
    pre = (funcs, plt, extra) computed by the parent process (parallel workers skip the disassembly scan)."""
    say = (lambda *a: None) if quiet else print
    global FN, FB, MODULE, FILEPFX
    if args.module:
        MODULE = args.module; FN = 'm%d_f_' % MODULE; FB = 'm%d_fb_' % MODULE; FILEPFX = 'm%d_' % MODULE
    elf = Elf(args.elf)
    if pre is not None:
        funcs, plt, extra, elf.br_targets = pre
    else:
        # the whole-disassembly scan (function list, extra entry points, jump tables) depends only on the ELF, the
        # disassembly and elfmodel.py: cached next to the output, keyed on those
        import hashlib, pickle
        hk = hashlib.sha256()
        hk.update(open(os.path.join(os.path.dirname(os.path.abspath(__file__)), 'elfmodel.py'), 'rb').read())
        hk.update(LINE_RE.pattern.encode())
        hk.update(open(args.elf, 'rb').read())
        st_ = os.stat(args.dis); hk.update(('%d %d' % (st_.st_size, int(st_.st_mtime))).encode())
        key = hk.hexdigest()
        cache = os.path.join(args.outdir, FILEPFX + 'translator_scan.pkl')
        got = None
        try:
            with open(cache, 'rb') as f: ck, got = pickle.load(f)
            if ck != key: got = None
        except Exception: got = None
        if got is not None:
            funcs, plt, extra, elf.br_targets = got
            say('disassembly scan: reused (%s)' % os.path.basename(cache))
        else:
            funcs = elf.functions()
            plt = elf.plt_map()
            extra = elf.extra_entries(args.dis, funcs)
            try:
                os.makedirs(args.outdir, exist_ok=True)
                with open(cache + '.tmp', 'wb') as f: pickle.dump((key, (funcs, plt, set(extra), getattr(elf, 'br_targets', {}))), f, protocol=pickle.HIGHEST_PROTOCOL)
                os.replace(cache + '.tmp', cache)
            except OSError: pass
        extra = set(extra)
        if args.known_entries and os.path.exists(args.known_entries):
            lo_, hi_ = elf.text; n0 = len(extra); fset = set(s for s, _ in funcs)
            for line in open(args.known_entries):
                line = line.split('#')[0].strip()
                if not line: continue
                parts = line.split()                    # "<hex>" for libgame.so, "m<N> <hex>" for extra module N
                if len(parts) == 2 and parts[0] == 'm%d' % MODULE and MODULE: line = parts[1]
                elif len(parts) != 1 or MODULE: continue
                try: v = int(line, 16)
                except ValueError: continue
                if lo_ <= v < hi_ and v % 4 == 0 and v not in fset: extra.add(v)
            say('entry points found at run time: %d added (%s)' % (len(extra) - n0, args.known_entries))
    tr = Translator(elf, funcs, plt, extra)
    tr.br_targets = getattr(elf, 'br_targets', {})
    tr.plt_slot = elf.plt_slots() if MODULE else {}
    tr.hooks = set()
    if args.hooks and os.path.exists(args.hooks):
        for line in open(args.hooks):
            line = line.split('#')[0].strip()
            if line and not MODULE: tr.hooks.add(int(line.split()[0], 16))
        say('diagnostic hooks: %d functions' % len(tr.hooks))
    tr.sl_sites = {}; tr.sl_sites_done = set()
    if args.sl_sites and os.path.exists(args.sl_sites) and not MODULE:
        for line in open(args.sl_sites):
            line = line.split('#')[0].split()
            if len(line) != 3: continue
            va, word, reg = int(line[0], 16), int(line[1], 16), int(line[2])
            raw = elf.read(va, 4); got = struct.unpack('<I', raw)[0] if raw and len(raw) == 4 else None
            if got is not None and got != word: sys.exit('sl sites: unexpected instruction at %#x (%08x, expected %08x)' % (va, got, word))
            tr.sl_sites[va] = reg
        say('script-string text accesses: %d' % len(tr.sl_sites))
    only_s = (open(args.only[1:]).read() if args.only and args.only.startswith('@') else args.only)
    only = set(int(x, 16) for x in only_s.split(',') if x.strip()) if only_s is not None else None
    sel = [f for f in tr.funcs if (only is None or f[0] in only)]
    if args.limit: sel = sel[:args.limit]
    return elf, funcs, plt, extra, tr, sel, only

def file_header(out):
    pass   # written by RecWriter.close (it needs the finished body to declare only the functions the file uses)

_CALLED_RE = re.compile(r'\b((?:m\d+_)?f_[0-9a-f]+)\(')
class RecWriter:
    """one generated rec_NNNN.c: collects the body, then writes the includes, prototypes for exactly the translated
    functions the body refers to (instead of including funcs.h, which declares all ~200000 of them and dominated the
    parse time of every small file), and the body -- through ChangedOnlyWriter, so unchanged files keep their date"""
    def __init__(self, path):
        self.path = path; self.parts = []
    def write(self, x): self.parts.append(x)
    def close(self):
        if self.parts is None: return
        body = ''.join(self.parts); self.parts = None
        names = sorted(set(_CALLED_RE.findall(body)))
        with ChangedOnlyWriter(self.path) as out:
            out.write('#include "rt.h"\n#include "imports.h"\n\n')
            if MODULE: out.write('#undef IMG\n#define IMG(a) (rt_mod_base[%d] + (uint64_t)(a))\n\n' % MODULE)
            if names: out.write(''.join('void %s(Ctx *c);\n' % n for n in names) + '\n')
            out.write(body)

LINE_RE_B = re.compile(LINE_RE.pattern.encode())

def plan_files(dis, sel, per_file, ins_per_file):
    """the serial translator's file split, computed up front: per function the number of disassembly lines it gets
    and the byte offset of its first line. Returns [(file_index, first_sel, end_sel, byte_offset)]."""
    starts = [s for s, _ in sel]; n = len(sel)
    count = [0] * n; first_off = [None] * n
    fi = 0; off = 0
    lo = sel[0][0] if sel else 0; hi = sel[-1][1] if sel else 0
    with open(dis, 'rb') as f:
        for line in f:
            m = LINE_RE_B.match(line.rstrip(b'\r\n'))
            if m:
                a = int(m.group(1), 16)
                if a >= lo:
                    if a >= hi: break
                    while fi < n and a >= sel[fi][1]: fi += 1
                    if fi >= n: break
                    if a >= sel[fi][0]:
                        count[fi] += 1
                        if first_off[fi] is None: first_off[fi] = off
            off += len(line)
    chunks = []; cur_start = 0; nfun = 0; fins = 0
    for i in range(n):
        if count[i]:
            nfun += 1; fins += count[i]
            if nfun % per_file == 0 or fins >= ins_per_file:
                chunks.append((len(chunks), cur_start, i + 1)); cur_start = i + 1; fins = 0
    chunks.append((len(chunks), cur_start, n))             # the last (possibly empty) file, as the serial loop leaves it
    plan = []
    for k, a_, b_ in chunks:
        o = next((first_off[i] for i in range(a_, b_) if first_off[i] is not None), None)
        plan.append((k, a_, b_, o))
    return plan

_W = {}
def _worker_init(argv, pre_path):
    import pickle
    args = parse_args(argv)
    with open(pre_path, 'rb') as f: pre = pickle.load(f)
    elf, funcs, plt, extra, tr, sel, only = setup(args, pre, quiet=True)
    _W.update(args=args, tr=tr, sel=sel)

def _stream_file(args, sel, a_, b_, off, flush):
    fi = a_; cur = []
    if off is not None and b_ > a_:
        hi = sel[b_ - 1][1]
        with open(args.dis, 'rb') as f:
            f.seek(off)
            for line in f:
                m = LINE_RE.match(line.decode('utf-8', 'replace').rstrip('\r\n'))
                if not m: continue
                a = int(m.group(1), 16)
                if a >= hi: break
                mn = m.group(2).strip(); ops = (m.group(3) or '')
                i = ops.find('//')
                if i >= 0: ops = ops[:i]
                while fi < b_ and a >= sel[fi][1]:
                    flush(sel[fi], cur); cur = []; fi += 1
                if fi >= b_: break
                if a >= sel[fi][0]: cur.append((a, mn, ops.strip()))
    while fi < b_:
        flush(sel[fi], cur); cur = []; fi += 1

def _worker_summary(job):
    """call-set summaries of the functions of one planned output file"""
    k, a_, b_, off = job
    args, tr, sel = _W['args'], _W['tr'], _W['sel']
    res = {}
    inl = {}
    def flush(fn, insns):
        sm = res[fn[0]] = callset_summary(tr, fn[0], fn[1], insns)
        if leaf_inlineable(tr, fn[0], fn[1], insns, sm): inl[fn[0]] = list(insns)
        elif len(insns) == 1 and insns[0][1] == 'b' and not tr.extra_entries.get(fn[0]) and fn[0] not in getattr(tr, 'hooks', ()):
            try: inl[('T', fn[0])] = label_addr(split_ops(insns[0][2])[0])      # trampoline
            except Exception: pass
        else:
            nc = nonleaf_candidate(tr, fn[0], fn[1], insns)
            if nc: inl[('N', fn[0])] = (list(insns), nc)
    _stream_file(args, sel, a_, b_, off, flush)
    return res, inl

def _worker_file(job):
    """translate one output file; returns the counters the serial loop keeps"""
    k, a_, b_, off, cs_path = job
    args, tr, sel = _W['args'], _W['tr'], _W['sel']
    if cs_path and getattr(tr, 'callsum', None) is None:
        import pickle
        with open(cs_path, 'rb') as f: tr.callsum, tr.inl, tr.tramp, tr.inl_nonleaf = pickle.load(f)
        tr.verify_callsets = os.environ.get('WZM_VERIFY_CALLSETS') == '1'
    tr.stats = collections.Counter(); tr.samples = collections.defaultdict(list); tr.encrypted = []; tr.sl_sites_done = set()
    res = dict(nfun=0, total_ins=0, unsup_funcs=0, unsup_ins=0, reach=[])
    out = RecWriter(os.path.join(args.outdir, FILEPFX + 'rec_%04d.c' % k))
    file_header(out)
    def flush(fn, insns):
        fc = emit_function(tr, fn[0], fn[1], insns, out)
        if not insns: return
        res['nfun'] += 1; res['total_ins'] += len(insns)
        if getattr(fc, 'unsup_reachable', 0): res['reach'].append((fn[0], fc.unsup_reachable, fc.reach is None))
        if fc.unsupported: res['unsup_funcs'] += 1; res['unsup_ins'] += len(fc.unsupported)
    fi = a_; cur = []
    if off is not None and b_ > a_:
        hi = sel[b_ - 1][1]
        with open(args.dis, 'rb') as f:
            f.seek(off)
            for line in f:
                m = LINE_RE.match(line.decode('utf-8', 'replace').rstrip('\r\n'))
                if not m: continue
                a = int(m.group(1), 16)
                if a >= hi: break
                mn = m.group(2).strip(); ops = (m.group(3) or '')
                i = ops.find('//')
                if i >= 0: ops = ops[:i]
                while fi < b_ and a >= sel[fi][1]:
                    flush(sel[fi], cur); cur = []; fi += 1
                if fi >= b_: break
                if a >= sel[fi][0]: cur.append((a, mn, ops.strip()))
    while fi < b_:
        flush(sel[fi], cur); cur = []; fi += 1
    out.close()
    res.update(stats=tr.stats, samples=dict(tr.samples), encrypted=tr.encrypted, sl_done=tr.sl_sites_done)
    return k, res

def main():
    args = parse_args()
    elf, funcs, plt, extra, tr, sel, only = setup(args)
    os.makedirs(args.outdir, exist_ok=True)
    if only is not None and not only:
        print('nothing to translate (empty --only list)'); return
    report = collections.Counter(); unsup_funcs = 0; total_ins = 0; unsup_ins = 0; reach_funcs = []; nfun = 0
    jobs = args.jobs or (os.cpu_count() or 1)
    if jobs > 1 and len(sel) > 2000:
        # parallel: same files and contents as the serial loop below, one output file per task
        import pickle, multiprocessing, time as _time
        t0 = _time.time()
        plan = plan_files(args.dis, sel, args.per_file, args.ins_per_file)
        print('translating %d files in %d processes (plan %.0f s)' % (len(plan), jobs, _time.time() - t0), flush=True)
        pre_path = os.path.join(args.outdir, FILEPFX + 'translator_pre.pkl')
        with open(pre_path, 'wb') as f: pickle.dump((funcs, plt, extra, tr.br_targets), f, protocol=pickle.HIGHEST_PROTOCOL)
        results = {}
        order = sorted(plan, key=lambda p: -(p[2] - p[1]))    # big files first
        cs_path = None
        with multiprocessing.get_context('spawn').Pool(jobs, initializer=_worker_init, initargs=(sys.argv[1:], pre_path)) as pool:
            if not MODULE and os.environ.get('WZM_CALLSETS', '1') != '0':
                # call sets: per-function register summaries, closed over the direct call graph (see Translator.call_set)
                t1 = _time.time(); summ = {}; inl = {}
                for r, il in pool.imap_unordered(_worker_summary, order): summ.update(r); inl.update(il)
                cs = callset_closure(summ)
                # trampolines (`b X` only) and non-leaf copies (their calls need bounded call sets)
                tramp = {k[1]: v for k, v in inl.items() if isinstance(k, tuple) and k[0] == 'T'}
                def res_t(t):
                    for _ in range(4):
                        if t not in tramp: break
                        t = tramp[t]
                    return t
                nonleaf = set()
                for k, v in list(inl.items()):
                    if isinstance(k, tuple) and k[0] == 'N':
                        ins_, calls = v; ok = True
                        for t in calls:
                            t = res_t(t)
                            kk = t if t in tr.fstarts else tr.entry_owner.get(t)
                            if t in tr.plt or kk is None or cs.get(kk, -1) == -1: ok = False; break
                        if ok: inl[k[1]] = ins_; nonleaf.add(k[1])
                inl = {k: v for k, v in inl.items() if not isinstance(k, tuple)}
                nred = sum(1 for v in cs.values() if v != -1)
                cs_path = os.path.join(args.outdir, FILEPFX + 'translator_callsets.pkl')
                with open(cs_path, 'wb') as f: pickle.dump((cs, inl, tramp, nonleaf), f, protocol=pickle.HIGHEST_PROTOCOL)
                print('inlining: %d leaf functions of at most %d instructions, %d small functions with calls (at most %d), %d trampolines' %
                      (len(inl) - len(nonleaf), INLINE_MAX, len(nonleaf), NONLEAF_MAX, len(tramp)), flush=True)
                print('call sets: %d of %d functions have a bounded register set (%.0f s)%s' % (
                    nred, len(cs), _time.time() - t1, ' [verify mode]' if os.environ.get('WZM_VERIFY_CALLSETS') == '1' else ''), flush=True)
            for k, res in pool.imap_unordered(_worker_file, [p + (cs_path,) for p in order]):
                results[k] = res
        os.remove(pre_path)
        if cs_path and os.path.exists(cs_path): os.remove(cs_path)
        for k in sorted(results):
            r = results[k]
            nfun += r['nfun']; total_ins += r['total_ins']; unsup_funcs += r['unsup_funcs']; unsup_ins += r['unsup_ins']
            reach_funcs += r['reach']; tr.encrypted += r['encrypted']; tr.sl_sites_done |= r['sl_done']
            tr.stats.update(r['stats'])
            for mn, lst in r['samples'].items():
                have = tr.samples[mn]
                for x in lst:
                    if len(have) < 3: have.append(x)
        file_idx = len(plan)
    else:
        # stream the disassembly once, grouping by function
        starts = [s for s, _ in sel]
        fi = 0; cur = []; file_idx = 0; out = None
        file_ins = [0]
        def new_file():
            nonlocal out, file_idx
            if out: out.close()
            out = RecWriter(os.path.join(args.outdir, FILEPFX + 'rec_%04d.c' % file_idx))
            file_header(out)
            file_idx += 1
        new_file()
        def flush(f, insns):
            nonlocal nfun, unsup_funcs, total_ins, unsup_ins, reach_funcs
            fc = emit_function(tr, f[0], f[1], insns, out)
            if not insns: return   # placeholder for an entry with no decoded code: does not count towards file splitting
            nfun += 1; total_ins += len(insns)
            if getattr(fc, 'unsup_reachable', 0):
                reach_funcs.append((f[0], fc.unsup_reachable, fc.reach is None))
            if fc.unsupported:
                unsup_funcs += 1; unsup_ins += len(fc.unsupported)
            file_ins[0] += len(insns)
            if nfun % args.per_file == 0 or file_ins[0] >= args.ins_per_file:
                new_file(); file_ins[0] = 0
        lo = sel[0][0] if sel else 0; hi = sel[-1][1] if sel else 0
        for a, mn, ops in parse_dis(args.dis, lo, hi):
            while fi < len(sel) and a >= sel[fi][1]:
                flush(sel[fi], cur); cur = []; fi += 1
            if fi >= len(sel): break
            if a >= sel[fi][0]: cur.append((a, mn, ops))
        while fi < len(sel):
            flush(sel[fi], cur); cur = []; fi += 1
        out.close()
    # a translation that splits into fewer files must not leave the old tail behind (it would be compiled and linked twice)
    k = file_idx
    while os.path.exists(os.path.join(args.outdir, FILEPFX + 'rec_%04d.c' % k)):
        os.remove(os.path.join(args.outdir, FILEPFX + 'rec_%04d.c' % k)); print('removed stale %srec_%04d.c' % (FILEPFX, k)); k += 1
    # headers
    with ChangedOnlyWriter(os.path.join(args.outdir, 'funcs.h')) as h:
        h.write('#pragma once\n')
        allnames = set(s for s, _ in tr.funcs) | set(tr.entry_owner)
        for s in sorted(allnames): h.write(('void ' + FN + '%x(Ctx *c);\n') % s)
    with ChangedOnlyWriter(os.path.join(args.outdir, FILEPFX + 'functable.c')) as h:
        h.write('#include "rt.h"\n#include "funcs.h"\n#include <stddef.h>\n')
        allnames = sorted(set(s for s, _ in sel) | set(e for e in tr.entry_owner if tr.entry_owner[e] in set(s for s, _ in sel)))
        h.write('typedef struct { uint64_t va; void (*fn)(Ctx *); } FnEnt;\n')
        tname = 'rt_fn_table' + ('_m%d' % MODULE if MODULE else '')
        h.write('const FnEnt %s[] = {\n' % tname)
        for s in allnames: h.write(('  {0x%x, ' + FN + '%x},\n') % (s, s))
        h.write('};\nconst size_t %s = %d;\n' % (tname.replace('table', 'count'), len(allnames)))
    imports = sorted(set(plt.values()) | set(s['name'] for s in elf.dynsyms() if s['shndx'] == 0 and s['name'] and s['type'] in (0, 2)))
    with ChangedOnlyWriter(os.path.join(args.outdir, 'imports.h')) as h:
        h.write('#pragma once\n')
        h.write('void rt_import_missing(Ctx *c, const char *name);\n')
        h.write('#define IMPCALL(n) do { if (imp_##n) imp_##n(c); else rt_import_missing(c, #n); } while (0)\n')
        for n in imports: h.write('void imp_%s(Ctx *c) __attribute__((weak));\n' % n)
    # the shims this module's imports can bind to (the loader looks names up in every module's table)
    if MODULE and os.path.exists(os.path.join(args.outdir, 'imports_table.c')): os.remove(os.path.join(args.outdir, 'imports_table.c'))
    with ChangedOnlyWriter(os.path.join(args.outdir, FILEPFX + 'imports_table.c')) as h:
        tname = 'rt_imp_table' + ('_m%d' % MODULE if MODULE else '')
        h.write('#include "rt.h"\n#include "imports.h"\n#include <stddef.h>\n')
        h.write('typedef struct { const char *name; void (*fn)(Ctx *); } ImpEnt;\n')
        h.write('const ImpEnt %s[] = {\n' % tname)
        for n in imports: h.write('  {"%s", imp_%s},\n' % (n, n))
        h.write('  {0, 0}\n};\nconst size_t %s = %d;\n' % (tname.replace('table', 'count'), len(imports)))
    with open(os.path.join(args.outdir, 'encrypted_functions.txt'), 'w') as h:
        for a in tr.encrypted: h.write('%x\n' % a)
    with open(os.path.join(args.outdir, 'translate_report.txt'), 'w') as r:
        r.write('encrypted functions (stored encrypted on disk, compiled as a call-reporting guard): %d\n' % len(tr.encrypted))
        r.write('functions translated: %d\ninstructions: %d\nfunctions with unsupported instructions: %d\nunsupported instructions: %d\n\n' % (
            nfun, total_ins, unsup_funcs, unsup_ins))
        r.write('functions with REACHABLE unsupported instructions: %d (of which %d have indirect jumps, reachability unknown)\n\n' % (
            len(reach_funcs), sum(1 for x in reach_funcs if x[2])))
        for fa, n, unk in reach_funcs: r.write('  func %x: %d reachable unsupported%s\n' % (fa, n, ' (has br)' if unk else ''))
        r.write('\n')
        for k, v in tr.stats.most_common():
            mn = k.split(':', 1)[1]
            r.write('%8d  %-40s e.g. %s\n' % (v, k, ' | '.join(tr.samples.get(mn, []))))
    print('functions %d  insns %d  unsupported-funcs %d  unsupported-insns %d  encrypted-funcs %d' % (nfun, total_ins, unsup_funcs, unsup_ins, len(tr.encrypted)))
    if nfun == 0 and len(sel) > 1000:   # nothing came out of the disassembly: a cut-off .dis file (interrupted earlier run)
        sys.exit('no functions found in %s: the disassembly file is empty or cut off. Delete it and build again.' % args.dis)
    if tr.sl_sites and not only:
        missing = sorted(set(tr.sl_sites) - tr.sl_sites_done)
        print('script-string text accesses translated: %d of %d%s' % (len(tr.sl_sites_done), len(tr.sl_sites),
              (' -- MISSING ' + ' '.join('%x' % m for m in missing)) if missing else ''))
        if missing: sys.exit('script-string text accesses not translated (encrypted or unreachable functions?)')

if __name__ == '__main__':
    main()
