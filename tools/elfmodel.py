"""elfmodel - minimal AArch64 ELF reader for the recompiler (no external deps)."""
import struct, bisect, re, collections

R_AARCH64_ABS64, R_AARCH64_GLOB_DAT, R_AARCH64_JUMP_SLOT, R_AARCH64_RELATIVE = 257, 1025, 1026, 1027

class Elf:
    def __init__(self, path):
        self.path = path
        self.d = d = open(path, 'rb').read()
        assert d[:4] == b'\x7fELF' and d[4] == 2 and d[5] == 1, 'not ELF64 LE'
        assert struct.unpack_from('<H', d, 0x12)[0] == 183, 'not AArch64'
        e_phoff, e_shoff = struct.unpack_from('<QQ', d, 0x20)
        e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx = struct.unpack_from('<HHHHH', d, 0x36)
        self.phdrs = []
        for i in range(e_phnum):
            typ, flg, off, va, pa, fs, ms, al = struct.unpack_from('<IIQQQQQQ', d, e_phoff + i * e_phentsize)
            self.phdrs.append(dict(type=typ, flags=flg, off=off, va=va, filesz=fs, memsz=ms, align=al))
        self.secs = []
        for i in range(e_shnum):
            name, typ, flags, addr, off, size, link, info, align, entsize = struct.unpack_from('<IIQQQQIIQQ', d, e_shoff + i * e_shentsize)
            self.secs.append(dict(name_off=name, type=typ, flags=flags, addr=addr, off=off, size=size, link=link, info=info, entsize=entsize))
        shstr = self.secs[e_shstrndx]
        for s in self.secs: s['name'] = self.cstr(shstr['off'] + s['name_off'])
        self.S = {s['name']: s for s in self.secs}
        self._syms = None

    def cstr(self, o):
        e = self.d.index(b'\0', o); return self.d[o:e].decode('latin1')

    def va2off(self, va):
        for p in self.phdrs:
            if p['type'] == 1 and p['va'] <= va < p['va'] + p['filesz']:
                return p['off'] + va - p['va']
        return None

    def read(self, va, n):
        o = self.va2off(va)
        return None if o is None else self.d[o:o + n]

    @property
    def text(self):
        t = self.S['.text']
        lo, hi = t['addr'], t['addr'] + t['size']
        plt = self.S.get('.plt')
        if plt:
            plt_end = (plt['addr'] + plt['size'] + 3) & ~3
            if plt_end < lo and (lo - plt_end) <= 0x10000:
                gap = self.read(plt_end, lo - plt_end)
                if gap and any(gap):
                    lo = plt_end
        return lo, hi

    # ---------------- symbols ----------------
    def dynsyms(self):
        if self._syms is not None: return self._syms
        ds, dstr = self.S.get('.dynsym'), self.S.get('.dynstr')
        out = []
        if ds:
            for i in range(ds['size'] // 24):
                st_name, st_info, st_other, st_shndx, st_value, st_size = struct.unpack_from('<IBBHQQ', self.d, ds['off'] + i * 24)
                out.append(dict(name=self.cstr(dstr['off'] + st_name), type=st_info & 0xf, bind=st_info >> 4, shndx=st_shndx, value=st_value, size=st_size))
        self._syms = out
        return out

    def symtab_funcs(self):
        """static .symtab FUNC symbols if present (test builds)"""
        st, sstr = self.S.get('.symtab'), self.S.get('.strtab')
        res = {}
        if not st: return res
        for i in range(st['size'] // 24):
            st_name, st_info, st_other, st_shndx, st_value, st_size = struct.unpack_from('<IBBHQQ', self.d, st['off'] + i * 24)
            if st_info & 0xf == 2 and st_shndx != 0 and st_value:
                res[st_value] = (self.cstr(sstr['off'] + st_name), st_size)
        return res

    def relocs(self):
        out = []
        for sec in ('.rela.dyn', '.rela.plt'):
            s = self.S.get(sec)
            if not s: continue
            for i in range(s['size'] // 24):
                r_off, r_info, r_add = struct.unpack_from('<QQq', self.d, s['off'] + i * 24)
                out.append((r_off, r_info & 0xffffffff, r_info >> 32, r_add))
        return out

    def plt_map(self):
        """PLT stub vaddr -> imported symbol name (external UND symbols only;
        self-defined ELF symbols go into _plt_local as stub -> local target vaddr)."""
        if not hasattr(self, '_plt_slots'): self._plt_slots = {}
        self._plt_local = {}
        syms = self.dynsyms()
        got2sym = {}
        got2local = {}
        for off, typ, si, add in self.relocs():
            if typ == R_AARCH64_JUMP_SLOT:
                sy = syms[si]
                if sy['shndx'] != 0 and sy['value'] != 0:
                    got2local[off] = sy['value']
                else:
                    got2sym[off] = sy['name']
        plt = self.S.get('.plt'); res = {}
        if not plt: return res
        a = plt['addr']
        while a + 8 <= plt['addr'] + plt['size']:
            o = self.va2off(a); ins = struct.unpack_from('<I', self.d, o)[0]
            if (ins & 0x9f00001f) == 0x90000010:  # adrp x16
                immlo = (ins >> 29) & 3; immhi = (ins >> 5) & 0x7ffff
                im = (immhi << 2) | immlo
                if im & (1 << 20): im -= 1 << 21
                page = (a & ~0xfff) + (im << 12)
                ldr = struct.unpack_from('<I', self.d, o + 4)[0]
                if (ldr & 0xffc003ff) == 0xf9400211:  # ldr x17, [x16, #imm]
                    slot = page + ((ldr >> 10) & 0xfff) * 8
                    stub = a
                    prev = struct.unpack_from('<I', self.d, o - 4)[0] if a > plt['addr'] else 0
                    if prev == 0xd503245f: stub = a - 4   # bti c
                    if stub != plt['addr']:
                        if slot in got2local:
                            self._plt_local[stub] = got2local[slot]
                            self._plt_slots[stub] = slot
                        elif slot in got2sym:
                            res[stub] = got2sym[slot]
                            self._plt_slots[stub] = slot
            a += 4
        return res

    def plt_local(self):
        """PLT stub vaddr -> local defined function vaddr (self-interposed PLT)"""
        if not hasattr(self, '_plt_local'): self.plt_map()
        return dict(self._plt_local)

    def plt_slots(self):
        """PLT stub vaddr -> its GOT slot vaddr (filled by plt_map)"""
        self.plt_map()
        return dict(self._plt_slots)

    # ---------------- functions ----------------
    def fdes(self):
        eh = self.S.get('.eh_frame')
        if not eh: return []
        d = self.d
        def uleb(o):
            r = s = 0
            while True:
                b = d[o]; o += 1; r |= (b & 0x7f) << s; s += 7
                if b < 0x80: return r, o
        def sleb(o):
            r = s = 0
            while True:
                b = d[o]; o += 1; r |= (b & 0x7f) << s; s += 7
                if b < 0x80:
                    if b & 0x40: r -= 1 << s
                    return r, o
        def enc_read(enc, o, va):
            fmt = enc & 0x0f
            if fmt in (0x00, 0x04, 0x0c): v = struct.unpack_from('<q' if fmt == 0x0c else '<Q', d, o)[0]; n = 8
            elif fmt == 0x03: v = struct.unpack_from('<I', d, o)[0]; n = 4
            elif fmt == 0x0b: v = struct.unpack_from('<i', d, o)[0]; n = 4
            elif fmt == 0x02: v = struct.unpack_from('<H', d, o)[0]; n = 2
            elif fmt == 0x0a: v = struct.unpack_from('<h', d, o)[0]; n = 2
            elif fmt == 0x01: v, o2 = uleb(o); n = o2 - o
            elif fmt == 0x09: v, o2 = sleb(o); n = o2 - o
            else: raise ValueError('enc %x' % enc)
            if (enc & 0x70) == 0x10: v += va
            return v, n
        cies = {}; res = []
        o = eh['off']; end = eh['off'] + eh['size']
        while o < end:
            length = struct.unpack_from('<I', d, o)[0]
            if length == 0: break
            if length == 0xffffffff: raise ValueError('64-bit eh_frame')
            hdr = o + 4; nxt = hdr + length
            cid = struct.unpack_from('<I', d, hdr)[0]
            if cid == 0:
                p = hdr + 5; aug = self.cstr(p); p += len(aug) + 1
                _, p = uleb(p); _, p = sleb(p); _, p = uleb(p)
                enc = 0
                if aug.startswith('z'):
                    _, p = uleb(p); q = p
                    for ch in aug[1:]:
                        if ch == 'R': enc = d[q]; q += 1
                        elif ch == 'P':
                            pe = d[q]; q += 1; _, n = enc_read(pe & 0x7f, q, eh['addr'] + (q - eh['off'])); q += n
                        elif ch == 'L': q += 1
                cies[o] = enc
            else:
                enc = cies.get(hdr - cid, 0)
                p = hdr + 4
                start, n = enc_read(enc, p, eh['addr'] + (p - eh['off'])); p += n
                rng, n = enc_read(enc & 0x0f, p, 0)
                if rng: res.append((start & 0xffffffffffffffff, rng))
            o = nxt
        return res

    def functions(self):
        """sorted, non-overlapping (start, end) list covering known code"""
        lo, hi = self.text
        starts = {}
        for s, r in self.fdes():
            if lo <= s < hi: starts[s] = max(starts.get(s, 0), s + r)
        for va, (name, size) in self.symtab_funcs().items():
            if lo <= va < hi and va not in starts: starts[va] = va + (size or 4)
        for s in self.dynsyms():
            if s['type'] == 2 and s['shndx'] != 0 and lo <= s['value'] < hi and s['value'] not in starts:
                starts[s['value']] = s['value'] + (s['size'] or 4)
        res = []
        for s in sorted(starts):
            e = starts[s]
            if res and s < res[-1][1]:
                # overlap: keep the earlier one, start a separate function anyway (alias entry handled later)
                continue
            res.append([s, e])
        # trim each to not exceed next start
        for i in range(len(res) - 1):
            if res[i][1] > res[i + 1][0]: res[i][1] = res[i + 1][0]
        return [tuple(x) for x in res]

    def _jt_fallback(self, a, breg, window, table_reg, lo, hi):
        """jump table whose table register was set up earlier than the tracker could follow: read the shape
        (adr base / load from [table, index] / add base, entry, lsl #2 / br) from the last instructions, the bound
        from the last 'cmp reg, #N' + 'b.hi', and the table from the last adrp+add into that register."""
        def rn(r):
            r = r.strip()
            return int(r[1:]) if len(r) > 1 and r[0] in 'xw' and r[1:].isdigit() else None
        LD = {'ldrb': (1, False), 'ldrh': (2, False), 'ldrsb': (1, True), 'ldrsh': (2, True)}
        base = lreg = treg = size = signed = n = None
        for b, mn, ops in reversed(window[:-1]):
            p = [x.strip() for x in ops.split(',')]
            if lreg is None and mn == 'add' and len(p) == 4 and rn(p[0]) == breg and rn(p[1]) == breg and p[3] in ('lsl #2', 'uxtb #2', 'uxth #2', 'sxtb #2', 'sxth #2'):
                lreg = rn(p[2])
            elif lreg is not None and treg is None and mn in LD and rn(p[0]) == lreg and p[1].startswith('['):
                treg = rn(p[1][1:]); size, signed = LD[mn]
            elif base is None and mn == 'adr' and rn(p[0]) == breg:
                m = re.match(r'^(0x[0-9a-f]+)', p[1]) if len(p) > 1 else None
                if m: base = int(m.group(1), 16)
            elif n is None and mn == 'cmp' and len(p) == 2 and p[1].startswith('#'):
                try: n = int(p[1][1:], 0)
                except ValueError: pass
        if lreg is None:
            # ldrsw form with the table register set up long before (hoisted out of a loop):
            # cmp wI, #N / b.hi ; ldrsw xL, [xT, xI, lsl #2] ; add xB, xL, xT (either order) ; br xB
            n = None; treg2 = None
            for b, mn, ops in reversed(window[:-1]):
                p = [x.strip() for x in ops.split(',')]
                if treg2 is None and mn == 'add' and len(p) == 3 and rn(p[0]) == breg:
                    lreg, treg2 = rn(p[1]), rn(p[2])
                elif treg2 is not None and mn == 'ldrsw' and len(p) >= 3 and rn(p[0]) == lreg and p[1].startswith('[') \
                        and rn(p[1][1:]) in (lreg, treg2) and p[-1].rstrip(']').strip() == 'lsl #2':
                    t_ = rn(p[1][1:])
                    if t_ != treg2: treg2 = t_          # 'add xB, xT, xL' order
                    treg = treg2; size, signed = 4, True
                elif treg is not None and n is None and mn == 'cmp' and len(p) == 2 and p[1].startswith('#'):
                    try: n = int(p[1][1:], 0)
                    except ValueError: pass
                    break
            tb = table_reg(treg) if treg is not None else None
            if tb is None or n is None or not (0 <= n < 1024): return None
            raw = self.read(tb, (n + 1) * 4)
            if not raw or len(raw) != (n + 1) * 4: return None
            tg = [tb + int.from_bytes(raw[k * 4:(k + 1) * 4], 'little', signed=True) for k in range(n + 1)]
            if not all(lo <= t < hi and abs(t - a) < (1 << 20) for t in tg): return None
            return tg
        tb = table_reg(treg) if treg is not None else None
        if None in (base, lreg, treg, n, tb) or not (0 <= n < 1024): return None
        raw = self.read(tb, (n + 1) * size)
        if not raw or len(raw) != (n + 1) * size: return None
        tg = [base + (int.from_bytes(raw[k * size:(k + 1) * size], 'little', signed=signed) << 2) for k in range(n + 1)]
        if not all(lo <= t < hi and abs(t - a) < (1 << 20) for t in tg): return None
        return tg

    def extra_entries(self, dis_path, funcs):
        """code addresses that must be callable but are not function starts:
        call targets, tail-call targets, code pointers in relocations, adr/adrp+add materialized code addresses."""
        from arm64rec import parse_dis
        lo, hi = self.text
        fst = set(s for s, _ in funcs)
        starts = [s for s, _ in funcs]
        plt = self.S.get('.plt'); plo = plt['addr'] if plt else 0; phi = plo + (plt['size'] if plt else 0)
        out = set()
        self.br_targets = {}       # br address -> every target of its jump table (only tables with a range check)
        def owner(a):
            i = bisect.bisect_right(starts, a) - 1
            return funcs[i] if i >= 0 and funcs[i][0] <= a < funcs[i][1] else None
        for off, typ, si, add in self.relocs():
            if typ == R_AARCH64_RELATIVE and lo <= add < hi and add not in fst: out.add(add)
        adrp = {}
        cur = None
        br_re = re.compile(r'^(0x[0-9a-f]+)')
        # jump tables (LLVM): cmp xI, #N / b.hi ; adrp+add xT = table ; adr xB = base ;
        # ldrb|ldrh|ldrsw wL, [xT, xI{, lsl #k}] ; add xB, xB, xL, lsl #2 ; br xB  -> targets base + (entry << 2)
        def rn(r):
            r = r.strip()
            return int(r[1:]) if len(r) > 1 and r[0] in 'xw' and r[1:].isdigit() else None
        tbl, adrb, bound, loaded, jt = {}, {}, {}, {}, {}
        bound_at, loaded_at, jt_at = {}, {}, {}       # address of the cmp behind a bound / a loaded entry / a table jump
        LD = {'ldrb': (1, False), 'ldrh': (2, False), 'ldrsb': (1, True), 'ldrsh': (2, True), 'ldrsw': (4, True)}
        jt_found = 0
        tbl_any = {}                                   # last adrp+add result per register in this function, never invalidated
        win = collections.deque(maxlen=14)
        hist = collections.deque(maxlen=256)           # the last instructions in address order, kept across function starts
        NOWRITE = ('cmp', 'cmn', 'tst', 'str', 'stp', 'stur', 'strb', 'strh', 'b', 'bl', 'cbz', 'cbnz', 'tbz', 'tbnz', 'ret', 'br', 'blr')
        def table_reg(treg):
            """table address in register treg: from this function's tracking, else from the nearest earlier
            'adrp xT, page' + 'add xT, xT, #off' in address order with nothing else writing xT in between (code the
            function splitter cut into pieces, e.g. libzgslppm's flattened state machines)"""
            if treg in tbl_any: return tbl_any[treg]
            off = None
            for b, mn, ops in reversed(list(hist)[:-1]):
                p = [x.strip() for x in ops.split(',')]
                if not p or rn(p[0]) != treg or mn in NOWRITE or mn.startswith('b.'): continue
                if off is None:
                    if mn == 'add' and len(p) == 3 and rn(p[1]) == treg and p[2].startswith('#'):
                        try: off = int(p[2][1:], 0)
                        except ValueError: return None
                        continue
                    return None
                if mn == 'adrp' and len(p) >= 2:
                    m = re.match(r'^(0x[0-9a-f]+)', p[1])
                    return int(m.group(1), 16) + off if m else None
                return None
            return None
        cur_owner = 0
        for a, mn, ops in parse_dis(dis_path):
            if cur is None or not (cur[0] <= a < cur[1]):
                o_ = owner(a)
                cur = o_ or (a, a + 4)
                if o_ is None and cur_owner is None: pass            # still in the same stretch of code without unwind info
                else: adrp = {}; tbl, adrb, bound, loaded, jt = {}, {}, {}, {}, {}; tbl_any = {}; win.clear(); bound_at = {}; loaded_at = {}; jt_at = {}
                cur_owner = o_
            win.append((a, mn, ops)); hist.append((a, mn, ops))
            p_ = [x.strip() for x in ops.split(',')]
            d_ = rn(p_[0]) if p_ and p_[0] else None
            if mn == 'cmp' and len(p_) == 2 and p_[1].startswith('#') and rn(p_[0]) is not None:
                try: bound[rn(p_[0])] = int(p_[1][1:], 0); bound_at[rn(p_[0])] = a
                except ValueError: pass
            elif mn in LD and len(p_) >= 3 and p_[1].startswith('[') and d_ is not None:
                t_ = rn(p_[1][1:]); i_ = rn(p_[2].rstrip(']'))
                if t_ in tbl and i_ is not None:
                    loaded[d_] = (tbl[t_], LD[mn][0], LD[mn][1], bound.get(i_))   # bound as of the load
                    loaded_at[d_] = bound_at.get(i_)                              # ... and where that cmp is
                else: loaded.pop(d_, None)
            elif mn == 'add' and len(p_) == 4 and d_ is not None and rn(p_[1]) == d_ and rn(p_[1]) in adrb and rn(p_[2]) in loaded \
                    and p_[3] in ('lsl #2', 'sxtb #2', 'sxth #2', 'sxtw #2', 'uxtb #2', 'uxth #2', 'uxtw #2'):
                jt[d_] = (adrb[rn(p_[1])],) + loaded[rn(p_[2])] + (2,); jt_at[d_] = loaded_at.get(rn(p_[2]))
            elif mn == 'add' and len(p_) == 3 and d_ is not None and any(
                    rn(t_) in tbl and rn(e_) in loaded and loaded[rn(e_)][1] == 4 and loaded[rn(e_)][0] == tbl[rn(t_)]
                    for t_, e_ in ((p_[1], p_[2]), (p_[2], p_[1]))):
                # ldrsw table: target = table + entry ('add xD, xT, xE' or, as obfuscated code writes it, 'add xD, xE, xT')
                t_, e_ = (p_[1], p_[2]) if rn(p_[1]) in tbl and rn(p_[2]) in loaded else (p_[2], p_[1])
                jt[d_] = (tbl[rn(t_)],) + loaded[rn(e_)] + (0,); jt_at[d_] = loaded_at.get(rn(e_))
            elif mn == 'br' and d_ not in jt:
                got = self._jt_fallback(a, d_, list(win), table_reg, lo, hi) if d_ is not None else None
                if got:
                    for ta in got:
                        if not (cur[0] <= ta < cur[1]) and ta not in fst: out.add(ta); jt_found += 1
                    self.jt_fallback = getattr(self, 'jt_fallback', 0) + 1
                else:
                    self.unresolved_br = getattr(self, 'unresolved_br', [])
                    self.unresolved_br.append(a)
            elif mn == 'br' and d_ in jt:
                base, table, size, signed, n, shift = jt[d_]
                guessed = False
                if n is None:
                    # the range check was made on a copy of the index ('and w9, w8, #0xff; cmp w9, #N; b.hi ...;
                    # and x8, x8, #0xff'): take the last 'cmp wX, #N' followed by b.hi/b.hs in this stretch, and
                    # accept the table only if every entry lands near the br
                    for k, (b_, mn_, ops_) in enumerate(list(win)):
                        q_ = [x.strip() for x in ops_.split(',')]
                        if mn_ == 'cmp' and len(q_) == 2 and q_[1].startswith('#') and \
                                any(m2 in ('b.hi', 'b.hs') for _, m2, _ in list(win)[k + 1:]):
                            try: n = int(q_[1][1:], 0); guessed = True
                            except ValueError: pass
                    if guessed and n is not None and 0 <= n < 1024:
                        raw = self.read(table, (n + 1) * size)
                        if not raw or len(raw) != (n + 1) * size or not all(
                                lo <= base + (int.from_bytes(raw[k * size:(k + 1) * size], 'little', signed=signed) << shift) < hi and
                                abs(base + (int.from_bytes(raw[k * size:(k + 1) * size], 'little', signed=signed) << shift) - a) < (1 << 20)
                                for k in range(n + 1)): n = None
                if n is None and cur == (a, a + 4):
                    # code outside any known function (the translator cuts it at every entry, so every target must
                    # be an entry) and no range check found: take entries while they stay valid code addresses near
                    # the br; an extra entry at a real instruction is harmless, a missing one stops the game
                    tg = []
                    for k in range(256):
                        raw = self.read(table + k * size, size)
                        if not raw or len(raw) != size: break
                        ta = base + (int.from_bytes(raw, 'little', signed=signed) << shift)
                        if not (lo <= ta < hi) or ta % 4 or abs(ta - a) >= (1 << 16): break
                        tg.append(ta)
                    for ta in tg:
                        if ta not in fst: out.add(ta); jt_found += 1
                    if tg: n = -1                       # handled
                if n is None:
                    self.jt_nobound = getattr(self, 'jt_nobound', []); self.jt_nobound.append(a)
                if n is not None and 0 <= n < 4096:
                    raw = self.read(table, (n + 1) * size)
                    if raw and len(raw) == (n + 1) * size:
                        tg_all = set()
                        for k in range(n + 1):
                            v = int.from_bytes(raw[k * size:(k + 1) * size], 'little', signed=signed)
                            ta = base + (v << shift)
                            tg_all.add(ta)
                            if lo <= ta < hi and not (cur[0] <= ta < cur[1]) and ta not in fst: out.add(ta); jt_found += 1
                        # the bound came from the index register's own range check (invalidated when it is written,
                        # kept across register copies), not guessed: the table lists every possible target
                        # recorded with the address of the range check: the translator uses the table as the
                        # complete target list only when nothing can enter the code between that cmp and the br
                        # (this scan is in address order, not control flow). A b.hi/b.hs must follow the cmp.
                        c_at = jt_at.get(d_)
                        if not guessed and c_at is not None and any(b_ > c_at and m_ in ('b.hi', 'b.hs') for b_, m_, _ in hist):
                            self.br_targets[a] = (tg_all, c_at)
            if mn == 'adr' and d_ is not None:
                m_ = br_re.match(p_[1]) if len(p_) > 1 else None
                if m_: adrb[d_] = int(m_.group(1), 16)
            elif mn == 'add' and len(p_) == 3 and p_[1] in adrp and p_[2].startswith('#') and d_ is not None:
                try: tbl[d_] = adrp[p_[1]] + int(p_[2][1:], 0); tbl_any[d_] = tbl[d_]
                except ValueError: pass
            elif d_ is not None and mn not in ('cmp', 'cmn', 'tst', 'str', 'stp', 'stur', 'strb', 'strh', 'b', 'bl', 'cbz', 'cbnz', 'tbz', 'tbnz', 'ret', 'br', 'blr') and not mn.startswith('b.'):
                for dct in (tbl, adrb, loaded, jt):            # the destination register now holds something else
                    if not (dct is jt and mn == 'add') and not (dct is loaded and mn in LD): dct.pop(d_, None)
                src_b = bound.get(rn(p_[1])) if mn in ('mov', 'sxtw', 'uxtw') and len(p_) == 2 and rn(p_[1]) is not None else None
                src_at = bound_at.get(rn(p_[1])) if src_b is not None else None
                bound.pop(d_, None); bound_at.pop(d_, None)
                if src_b is not None: bound[d_] = src_b; bound_at[d_] = src_at   # register copy keeps the range check
                if mn == 'mov' and len(p_) == 2 and rn(p_[1]) is not None:   # register copy of a table / base address
                    if rn(p_[1]) in tbl: tbl[d_] = tbl[rn(p_[1])]; tbl_any[d_] = tbl[d_]
                    if rn(p_[1]) in adrb: adrb[d_] = adrb[rn(p_[1])]
            if mn in ('bl', 'b') or mn.startswith('b.') or mn in ('cbz', 'cbnz', 'tbz', 'tbnz'):
                t = ops.split(',')[-1].strip()
                m = br_re.match(t)
                if m:
                    ta = int(m.group(1), 16)
                    if lo <= ta < hi and not (cur[0] <= ta < cur[1]) and ta not in fst: out.add(ta)
            elif mn == 'adr':
                p = ops.split(','); m = br_re.match(p[1].strip())
                if m:
                    ta = int(m.group(1), 16)
                    if lo <= ta < hi and not (cur[0] <= ta < cur[1]) and ta not in fst: out.add(ta)
            elif mn == 'adrp':
                p = ops.split(','); m = br_re.match(p[1].strip())
                if m: adrp[p[0].strip()] = int(m.group(1), 16)
            elif mn == 'add':
                p = [x.strip() for x in ops.split(',')]
                if len(p) == 3 and p[1] in adrp and p[2].startswith('#'):
                    try: ta = adrp[p[1]] + int(p[2][1:], 0)
                    except ValueError: ta = -1
                    if lo <= ta < hi and not (cur[0] <= ta < cur[1]) and ta not in fst: out.add(ta)
            # any write to a register invalidates its adrp tracking (approximate: dest operand)
            if mn not in ('adrp',):
                p = ops.split(',')
                if p and p[0].strip() in adrp and mn not in ('str', 'stp', 'stur', 'strb', 'strh', 'cmp', 'cmn', 'tst', 'b', 'bl', 'cbz', 'cbnz', 'tbz', 'tbnz', 'ret', 'br', 'blr'):
                    if mn != 'add': adrp.pop(p[0].strip(), None)
        out = set(a for a in out if not (plo <= a < phi) and a % 4 == 0)
        self.jump_table_entries = jt_found
        return out
