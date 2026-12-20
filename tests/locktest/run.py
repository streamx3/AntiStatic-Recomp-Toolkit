"""AntiStatic lock test: the translator's locked read-modify-writes run from four threads at once.

    python3 tests/locktest/run.py [--passes N]

Assembles tests/locktest/locks.s (GNU as), wraps it in a PE32 program as the self-test does,
translates it with translator/recomp.py, builds the C with the CPU core (runtime/cpu) and harness.c,
and runs lock_worker from four threads on one shared page: every locked add, inc, dec, sub, adc, sbb,
and, or, xor, not, neg, bts, btr and btc must count exactly (a lost update shows as a short count).
Also compares a locked neg's flags with a plain neg's on 100,000 values. Needs gcc, binutils, a
multi-core x86-64 host and Python with capstone. Exit status 0 = every count exact.
"""
import argparse, hashlib, os, subprocess, sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
BUILD = os.path.join(ROOT, 'build', 'locktest')
sys.path.insert(0, os.path.join(ROOT, 'tests', 'selftest'))
import run as selftest            # make_pe, sh, BASE, TEXT_RVA


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--passes', type=int, default=1000000)
    args = ap.parse_args()
    sh = selftest.sh
    os.makedirs(BUILD, exist_ok=True)
    o, elf, raw = (os.path.join(BUILD, n) for n in ('locks.o', 'locks.elf', 'text.bin'))
    sh('as', '--32', '-o', o, os.path.join(HERE, 'locks.s'))
    sh('ld', '-m', 'elf_i386', '-Ttext=0x%x' % (selftest.BASE + selftest.TEXT_RVA), '-e', 'lock_entry', '-o', elf, o)
    sh('objcopy', '-O', 'binary', '-j', '.text', elf, raw)
    syms = {l.split()[2]: int(l.split()[0], 16) for l in sh('nm', elf).splitlines() if len(l.split()) == 3}
    text = open(raw, 'rb').read()
    pe = selftest.make_pe(text, syms['lock_entry'])
    open(os.path.join(BUILD, 'locktest.exe'), 'wb').write(pe)
    image = os.path.join(BUILD, 'image.bin')
    open(image, 'wb').write(pe[:0x400] + bytes(selftest.TEXT_RVA - 0x400) + text)
    cfg = os.path.join(BUILD, 'locktest_cfg.py')
    open(cfg, 'w').write('NAME = "locktest"\nMODULES = [dict(file="locktest.exe", sha256="%s")]\n'
                         'EXTRA_ENTRIES = [0x%x, 0x%x]\nNOT_ENTRIES = []\nJUMP_TABLES = {}\nNORETURN_IMPORTS = []\n'
                         % (hashlib.sha256(pe).hexdigest(), syms['lock_worker'], syms['lock_negcheck']))
    gen = os.path.join(BUILD, 'gen')
    os.makedirs(gen, exist_ok=True)
    sh(os.environ.get('PYTHON', sys.executable), os.path.join(ROOT, 'translator', 'recomp.py'), BUILD, cfg, gen)
    exe = os.path.join(BUILD, 'harness')
    srcs = sorted(os.path.join(gen, f) for f in os.listdir(gen) if f.endswith('.c'))
    sh('gcc', '-std=gnu11', '-O2', '-w', '-fno-strict-aliasing', '-frounding-math', '-DCPU_FAST_MEM',
       '-I' + gen, '-I' + os.path.join(ROOT, 'runtime', 'cpu'), '-I' + os.path.join(ROOT, 'tests', 'selftest'),
       '-o', exe, os.path.join(HERE, 'harness.c'), os.path.join(ROOT, 'runtime', 'cpu', 'fpu.c'), *srcs,
       '-lm', '-pthread')
    r = subprocess.run([exe, image, '%x' % syms['lock_worker'], '%x' % syms['lock_negcheck'], str(args.passes)])
    sys.exit(r.returncode)


if __name__ == '__main__':
    main()
