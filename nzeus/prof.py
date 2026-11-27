#!/usr/bin/env python3
"""Turns a prof.so sample file into a list of where the time went.

    nzeus/prof.py SAMPLES [LOCAL_FILE...]

Each LOCAL_FILE is a copy (with symbols) of a program or library the samples
were taken in, matched to the console's mapping by its file name. Samples in
an anonymous executable mapping are the recompiler's generated code."""
import bisect, collections, os, subprocess, sys

samples, maps = [], []
lines = open(sys.argv[1]).read().split('\n')
i = lines.index('MAPS')
for l in lines[:i]:
    pc, ra = l.split()
    samples.append((int(pc, 16), int(ra, 16)))
for l in lines[i + 1:]:
    f = l.split()
    if len(f) < 5:
        continue
    a, b = (int(x, 16) for x in f[0].split('-'))
    maps.append((a, b, f[1], int(f[2], 16), f[5] if len(f) > 5 else ''))

local = {os.path.basename(p): p for p in sys.argv[2:]}
syms = {}


def symbols(path):
    if path not in syms:
        out = subprocess.run(['llvm-nm', '-n', '--defined-only', path], capture_output=True, text=True).stdout
        tab = []
        for l in out.split('\n'):
            f = l.split()
            if len(f) == 3 and f[1] in 'tTwW':
                tab.append((int(f[0], 16), f[2]))
        # file offset -> address: the PT_LOAD segments
        out = subprocess.run(['llvm-readelf', '-lW', path], capture_output=True, text=True).stdout
        loads = []
        for l in out.split('\n'):
            f = l.split()
            if f and f[0] == 'LOAD':
                loads.append((int(f[1], 16), int(f[2], 16), int(f[4], 16)))
        syms[path] = (tab, [a for a, _ in tab], loads)
    return syms[path]


def where(pc):
    for a, b, perm, off, name in maps:
        if a <= pc < b:
            if not name:
                return 'JIT code' if 'x' in perm else '[anon %08x]' % a
            base = os.path.basename(name)
            if base not in local:
                return base
            tab, addrs, loads = symbols(local[base])
            foff = pc - a + off
            for o, v, sz in loads:
                if o <= foff < o + sz:
                    va = foff - o + v
                    k = bisect.bisect_right(addrs, va) - 1
                    return '%s:%s' % (base, tab[k][1] if k >= 0 else '?')
            return base
    return '[%08x]' % pc


count = collections.Counter(where(pc) for pc, _ in samples)
caller = collections.Counter(where(ra) for pc, ra in samples if where(pc) == 'JIT code')
total = len(samples)
print('%d samples (%.1f s at 250 Hz)' % (total, total / 250))
for name, c in count.most_common(40):
    print('%6.2f%%  %s' % (100 * c / total, name))
if caller:
    print('\nJIT code, by ra (often the caller, or a C helper the block calls):')
    for name, c in caller.most_common(10):
        print('%6.2f%%  %s' % (100 * c / total, name))
