#!/usr/bin/env python3
"""build.py - SAOUB:FORGE Native PC Static Recompilation build pipeline.

Steps:
  1. Disassemble apk_lib/libapp.so with llvm-objdump
  2. Translate ARM64 -> C with tools/arm64rec.py
  3. Compile generated C files + runtime/ in parallel with llvm-mingw clang
  4. Link into build/saoub.exe
"""
import argparse, concurrent.futures, glob, hashlib, os, platform, shutil, subprocess, sys, time

HERE = os.path.dirname(os.path.abspath(__file__))

RUNTIME_SOURCES = [
    'rt.c',
    'inflate.c',
    'shims_core.c',
    'shims_libc.c',
    'shims_libm_str.c',
    'shims_pthread.c',
    'shims_io.c',
    'shims_sys.c',
    'shims_proc.c',
    'shims_misc.c',
    'shims_android.c',
    'shims_gles.c',
    'saoub_upscale.c',
    'saoub_video.c',
    'saoub_osd.c',
    'shims_opensles.c',
    'shims_saoub_extra.c',
    'saoub_bitmap.c',
    'saoub_http.c',
    'saoub_shop.c',
    'jni_table.c',
    'jni.c',
    'saoub_compat.c',
    'main_saoub.c',
]

def run(cmd, **kw):
    print('>', ' '.join(cmd) if isinstance(cmd, list) else cmd, flush=True)
    subprocess.check_call(cmd, **kw)

def find_tool(tc, name, win):
    if tc:
        p = os.path.join(tc, 'bin', name + ('.exe' if win else ''))
        if os.path.exists(p):
            return p
    p = shutil.which(name)
    if not p:
        sys.exit(f'Cannot find {name}. Run tools/setup_toolchain.ps1 first or pass --toolchain.')
    return p

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--game', default=os.path.join(HERE, 'apk_lib', 'libapp.so'))
    ap.add_argument('--out', default=os.path.join(HERE, 'build'))
    ap.add_argument('--toolchain', default=os.path.join(HERE, '_toolchain', 'llvm-mingw'))
    ap.add_argument('--jobs', type=int, default=os.cpu_count() or 4)
    ap.add_argument('--opt', default='-O1', help='Optimization level for generated C (-O1 recommended for first build)')
    ap.add_argument('--translate-only', action='store_true', help='Stop after translating to C (skip compilation)')
    ap.add_argument('--skip-translate', action='store_true')
    args = ap.parse_args()

    win = platform.system() == 'Windows'
    cc = find_tool(args.toolchain, 'x86_64-w64-mingw32-clang' if win else 'clang', win)
    objdump = find_tool(args.toolchain, 'llvm-objdump', win)

    os.makedirs(args.out, exist_ok=True)
    dis = os.path.join(args.out, 'libapp.dis')
    gen = os.path.join(args.out, 'gen')
    objdir = os.path.join(args.out, 'obj')
    os.makedirs(gen, exist_ok=True)
    os.makedirs(objdir, exist_ok=True)

    # Step 1 & 2: Disassemble + Translate
    ft = os.path.join(gen, 'functable.c')
    if not args.skip_translate:
        import struct
        # Detect FORGE code caves in the gap between .plt and .text (e.g. 0xc5c630..0xc5d000 in 2.0.26+)
        cave_lo = cave_hi = 0
        cave_entries = set()
        with open(args.game, 'rb') as f:
            elf_bytes = bytearray(f.read())
        e_shoff = struct.unpack_from('<Q', elf_bytes, 40)[0]
        e_shentsize, e_shnum, e_shstrndx = struct.unpack_from('<HHH', elf_bytes, 58)
        shstr_off = struct.unpack_from('<Q', elf_bytes, e_shoff + e_shstrndx * e_shentsize + 24)[0]
        shstr_sz  = struct.unpack_from('<Q', elf_bytes, e_shoff + e_shstrndx * e_shentsize + 32)[0]
        shstr = bytes(elf_bytes[shstr_off:shstr_off + shstr_sz])
        sec_plt = sec_text = None
        for i in range(e_shnum):
            o = e_shoff + i * e_shentsize
            no = struct.unpack_from('<I', elf_bytes, o)[0]
            nm = shstr[no:shstr.index(0, no)].decode('latin1')
            if nm == '.plt':
                sec_plt = (o, struct.unpack_from('<Q', elf_bytes, o + 16)[0], struct.unpack_from('<Q', elf_bytes, o + 32)[0])
            elif nm == '.text':
                sec_text = (o, struct.unpack_from('<Q', elf_bytes, o + 16)[0], struct.unpack_from('<Q', elf_bytes, o + 24)[0], struct.unpack_from('<Q', elf_bytes, o + 32)[0])
        if sec_plt and sec_text:
            plt_end = (sec_plt[1] + sec_plt[2] + 3) & ~3
            text_lo, text_off, text_sz = sec_text[1], sec_text[2], sec_text[3]
            if plt_end < text_lo and (text_lo - plt_end) <= 0x10000 and any(elf_bytes[plt_end:text_lo]):
                cave_lo, cave_hi = plt_end, text_lo
                for a in range(text_lo, text_lo + text_sz, 4):
                    w = struct.unpack_from('<I', elf_bytes, text_off + (a - text_lo))[0]
                    op = (w >> 26) & 0x3f
                    if op == 5 or op == 37:  # B or BL
                        imm = w & 0x3ffffff
                        if imm & (1 << 25): imm -= (1 << 26)
                        tgt = a + (imm << 2)
                        if cave_lo <= tgt < cave_hi:
                            cave_entries.add(tgt)
                            if op == 5:  # B into code cave -> code cave branches back to a + 4
                                cave_entries.add(a + 4)

        need_dis = (not os.path.exists(dis) or os.path.getsize(dis) == 0 or os.path.getmtime(args.game) > os.path.getmtime(dis))
        if not need_dis and cave_lo:
            # Verify existing libapp.dis actually includes the .plt..text code-cave gap
            with open(dis, 'rb') as f:
                head = f.read(2 * 1024 * 1024)
            if f'{cave_lo:x}:'.encode() not in head:
                need_dis = True

        t0 = time.time()
        if need_dis:
            dis_target = args.game
            cave_tmp_elf = None
            if cave_lo and sec_text:
                delta = sec_text[1] - cave_lo
                struct.pack_into('<Q', elf_bytes, sec_text[0] + 16, sec_text[1] - delta)
                struct.pack_into('<Q', elf_bytes, sec_text[0] + 24, sec_text[2] - delta)
                struct.pack_into('<Q', elf_bytes, sec_text[0] + 32, sec_text[3] + delta)
                cave_tmp_elf = os.path.join(args.out, 'libapp_with_caves.so')
                with open(cave_tmp_elf, 'wb') as f:
                    f.write(elf_bytes)
                dis_target = cave_tmp_elf
                print(f'[1/4] Disassembling {args.game} (including FORGE code-cave gap {cave_lo:#x}..{cave_hi:#x}, {len(cave_entries)} entries)...', flush=True)
            else:
                print(f'[1/4] Disassembling {args.game}...', flush=True)
            dis_tmp = dis + '.tmp'
            with open(dis_tmp, 'wb') as f:
                subprocess.check_call([objdump, '-d', '--no-show-raw-insn', dis_target], stdout=f)
            os.replace(dis_tmp, dis)
            if cave_tmp_elf and os.path.exists(cave_tmp_elf):
                os.remove(cave_tmp_elf)
            print(f'      Disassembled in {time.time() - t0:.1f}s ({os.path.getsize(dis)/1e6:.1f} MB)', flush=True)
        else:
            print(f'[1/4] Reusing existing disassembly: {dis}', flush=True)

        t1 = time.time()
        print('[2/4] Translating ARM64 -> C via arm64rec.py...', flush=True)
        cmd = [sys.executable, os.path.join(HERE, 'tools', 'arm64rec.py'), args.game, dis, gen]
        merged_entries = set(cave_entries)
        known = os.path.join(HERE, 'known_entries.txt')
        if os.path.exists(known):
            with open(known, 'r') as kf:
                for line in kf:
                    s = line.strip().split('#')[0].strip()
                    if s:
                        merged_entries.add(int(s, 16))
        if merged_entries:
            merged_path = os.path.join(args.out, 'merged_entries.txt')
            with open(merged_path, 'w') as mf:
                for a in sorted(merged_entries):
                    mf.write(f'{a:x}\n')
            cmd += ['--known-entries', merged_path]
        run(cmd)
        print(f'      Translation finished in {time.time() - t1:.1f}s', flush=True)

    if args.translate_only:
        print('Done (--translate-only).')
        return

    # Step 3: Compile runtime + generated C in parallel
    rt_dir = os.path.join(HERE, 'runtime')
    common_flags = [
        '-std=gnu11',
        '-I' + rt_dir,
        '-Wno-unused-variable', '-Wno-unused-label', '-Wno-unused-function',
        '-Wno-incompatible-pointer-types', '-Wno-int-conversion',
        '-fno-strict-aliasing',
    ]
    if win:
        common_flags += ['-D_WIN32_WINNT=0x0A00', '-DWIN32_LEAN_AND_MEAN']

    gen_files = sorted(glob.glob(os.path.join(gen, '*.c')))
    rt_files = [os.path.join(rt_dir, f) for f in RUNTIME_SOURCES]
    all_jobs = []
    for src in rt_files:
        o = os.path.join(objdir, 'rt_' + os.path.basename(src) + '.o')
        all_jobs.append((src, o, ['-O2'] + common_flags))
    for src in gen_files:
        o = os.path.join(objdir, os.path.basename(src) + '.o')
        all_jobs.append((src, o, [args.opt, '-march=x86-64-v3'] + common_flags))

    to_build = []
    for src, o, flags in all_jobs:
        if not os.path.exists(o) or os.path.getmtime(o) < os.path.getmtime(src):
            to_build.append((src, o, flags))

    print(f'[3/4] Compiling {len(to_build)}/{len(all_jobs)} C files using {args.jobs} threads ({args.opt})...', flush=True)
    t2 = time.time()
    done = 0

    def compile_one(item):
        src, o, flags = item
        r = subprocess.run([cc, '-c', src, '-o', o] + flags, capture_output=True, text=True)
        if r.returncode != 0:
            return (src, r.stderr)
        return (src, None)

    errors = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as ex:
        for src, err in ex.map(compile_one, to_build):
            done += 1
            if err:
                errors.append((src, err))
                print(f'ERROR compiling {src}:\n{err}', file=sys.stderr, flush=True)
                if len(errors) >= 5:
                    break
            elif done % 25 == 0 or done == len(to_build):
                elapsed = time.time() - t2
                print(f'      compiled {done}/{len(to_build)} ({elapsed:.1f}s)', flush=True)

    if errors:
        sys.exit(f'Compilation failed with {len(errors)} error(s).')

    # Step 4: Link
    exe = os.path.join(args.out, 'saoub.exe' if win else 'saoub')
    objs = [o for _, o, _ in all_jobs]
    rsp = os.path.join(args.out, 'objs.rsp')
    with open(rsp, 'w', encoding='utf-8') as f:
        for o in objs:
            f.write('"' + o.replace('\\', '/') + '"\n')

    print(f'[4/4] Linking {exe}...', flush=True)
    link_cmd = [cc, '@' + rsp, '-o', exe, '-fuse-ld=lld']
    if win:
        link_cmd += ['-Wl,--stack,16777216', '-lws2_32', '-lwinmm', '-lbcrypt', '-ldbghelp', '-lpsapi', '-liphlpapi', '-lwinhttp', '-lsynchronization', '-lgdi32', '-luser32', '-lmfplat', '-lmfreadwrite', '-lmfuuid', '-luuid', '-lole32', '-lpthread']
    else:
        link_cmd += ['-lm', '-lpthread', '-ldl']
    t3 = time.time()
    run(link_cmd)
    print(f'=== SUCCESS! Built {exe} ({os.path.getsize(exe)/1e6:.1f} MB) in {time.time() - t3:.1f}s ===', flush=True)

if __name__ == '__main__':
    main()
