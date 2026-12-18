"""Reads a memprof dump: live sampled bytes by owner.

usage: report.py DUMP.txt [--top N] [--depth D] [--grep TEXT]
DUMP.sparse.txt (MEMPROF_PAGES=1) gives instead the bytes of nearly empty heap
pages each owner's blocks hold.
The owner of a block is the first frame outside the allocator, libc, libstdc++
and std:: templates; --depth D prints D frames from there.
"""
import bisect
import collections
import subprocess
import sys

dump = sys.argv[1]
sparse = dump.endswith('.sparse.txt')
base = dump[:-len('.sparse.txt')] if sparse else dump[:-4]
top = int(sys.argv[sys.argv.index('--top') + 1]) if '--top' in sys.argv else 40
depth = int(sys.argv[sys.argv.index('--depth') + 1]) if '--depth' in sys.argv else 1
grep = sys.argv[sys.argv.index('--grep') + 1] if '--grep' in sys.argv else None

maps = []
for line in open(base + '.maps'):
    parts = line.split()
    if len(parts) < 6 or 'x' not in parts[1]:
        continue
    lo, hi = (int(x, 16) for x in parts[0].split('-'))
    maps.append((lo, hi, int(parts[2], 16), parts[5]))
maps.sort()
starts = [m[0] for m in maps]

rows = []
for line in open(dump):
    f = line.split()
    rows.append((int(f[0]), int(f[1]), [int(x, 16) for x in f[2:]]))

# module -> {file offset}
need = collections.defaultdict(set)
def locate(pc):
    i = bisect.bisect_right(starts, pc) - 1
    if i < 0 or pc >= maps[i][1]:
        return None
    lo, hi, off, path = maps[i]
    return path, pc - lo + off
for _, _, pcs in rows:
    for pc in pcs:
        loc = locate(pc - 1)
        if loc:
            need[loc[0]].add(loc[1])

names = {}
for path, offs in need.items():
    offs = sorted(offs)
    # Turn a file offset into an address the way the ELF's load segments do
    try:
        hdr = subprocess.run(['readelf', '-lW', path], capture_output=True, text=True).stdout
    except Exception:
        hdr = ''
    segs = []
    for l in hdr.splitlines():
        p = l.split()
        if p and p[0] == 'LOAD':
            segs.append((int(p[1], 16), int(p[2], 16), int(p[4], 16)))  # offset, vaddr, filesz
    def vaddr(o):
        for so, sv, sz in segs:
            if so <= o < so + sz:
                return o - so + sv
        return o
    out = subprocess.run(['addr2line', '-f', '-C', '-e', path] + [hex(vaddr(o)) for o in offs],
                         capture_output=True, text=True).stdout.split('\n')
    base = path.rsplit('/', 1)[-1]
    for k, o in enumerate(offs):
        fn = out[2 * k] if 2 * k < len(out) else '??'
        names[(path, o)] = fn if fn != '??' else base + '+' + hex(o)

SKIP = ('malloc', 'calloc', 'realloc', 'operator new', 'operator delete', 'std::', '__gnu_cxx::',
        'posix_memalign', 'aligned_alloc', 'memalign', 'strdup', '__libc', '_IO_', '__GI_',
        'libc.so', 'libstdc++', 'g_malloc', 'g_slice', 'g_realloc')
def name(pc):
    loc = locate(pc - 1)
    return names.get(loc, '??') if loc else hex(pc)
def boring(n):
    return n.startswith(SKIP) or 'libc.so' in n or 'libstdc++' in n

total = 0
by = collections.Counter()
for weight, _, pcs in rows:
    frames = [name(pc) for pc in pcs]
    i = 0
    while i < len(frames) - 1 and boring(frames[i]):
        i += 1
    key = '  <  '.join(f[:110] for f in frames[i:i + depth])
    if grep and grep not in ' '.join(frames):
        continue
    total += weight
    by[key] += weight

what = 'of nearly empty heap pages held, by the blocks on them' if sparse else 'live in sampled blocks'
print(f'{total / 2**20:.0f} MB {what} ({dump})')
for key, w in by.most_common(top):
    print(f'{w / 2**20:8.1f}  {key}')
