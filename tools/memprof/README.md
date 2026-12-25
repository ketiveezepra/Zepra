# memprof

A sampling heap profiler for the browser on Linux: which code owns the memory that is live, and how much of
malloc's heap is free (holes). Built for the beta's memory steps (`plans/pending/zepra-beta.md`, 1.4).

```bash
tools/memprof/memory.sh --out /tmp/mp --bin build_release/bin/zepra_browser
python3 tools/memprof/report.py /tmp/mp/dump-stage11.txt --top 30
python3 tools/memprof/report.py /tmp/mp/dump-stage11.txt --grep 'Object::set' --depth 3
```

- `memprof.c` is loaded with `LD_PRELOAD`. It wraps malloc and its relatives, samples about one allocation per
  64 KB with its call stack (each sample stands for 64 KB, or its own size if larger), and forgets a sample when
  its block is freed. It is active only in `zepra_browser`, so the scripts around it are not profiled.
- `memory.sh` runs the memory check (`tools/beta-sweep/run.sh --memory`; other options pass through) and takes
  a dump at every stage it records, plus one every 10 s (`dump-auto-NNN`). The check stops the browser right
  after its last stage (tabs closed), so that stage is the last `dump-auto` file.
- `report.py` names each stack's owner (the first frame outside malloc, libc, libstdc++ and `std::`) and adds up
  live bytes by owner. `--depth N` shows N frames from there; `--grep TEXT` keeps stacks with that text.

Each dump has three files: `.txt` (bytes by stack), `.maps` (to name the addresses) and `.info` (malloc's
`in_use` and `free` totals and `/proc/self/smaps_rollup`). `in_use` is live data; `free` is space malloc holds,
partly resident: holes.

**Sampling raises RSS.** Taking stacks slows allocation, and BBC News then reaches about 1.5 GB instead of 390
MB. The live bytes by owner stay right (223 MB sampled against 209 MB in use without sampling), but read RSS and
holes from a run with `--totals`, which samples nothing.

**Short peaks.** A spike of a second or less falls between the timed dumps. With `MEMPROF_PEAK_MB=700` the profiler
looks at RSS every 2 ms and dumps (`dump-peak-MB`, with a `.smaps`) when it first passes 700 MB, then at each 25 %
more. For one site, load the profiler around the sweep (`memory.sh` shows how to build `memprof.so`):

```bash
MEMPROF_EXE=zepra_browser MEMPROF_DIR=/tmp/mp MEMPROF_PEAK_MB=700 LD_PRELOAD=/tmp/mp/memprof.so \
    tools/beta-sweep/run.sh --only "BBC News" --out /tmp/mp/sweep
python3 tools/memprof/report.py /tmp/mp/dump-peak-02138.txt --top 10 --depth 8
```

**Pages: what holds the holes.** With `MEMPROF_PAGES=1` the profiler also marks where every live block starts
(one bit per 16 bytes, no lock), and each dump scores every resident page of the heap by how full it is:

```bash
MEMPROF_PAGES=1 MEMPROF_RATE=16384 tools/memprof/memory.sh --out /tmp/mp --bin build_release/bin/zepra_browser
cat /tmp/mp/dump-stage11.pages                                   # pages by fill; block sizes on nearly empty ones
python3 tools/memprof/report.py /tmp/mp/dump-stage11.sparse.txt --top 20   # who holds the nearly empty pages
```

A page with no live block ("0 (free, held)") is free memory glibc keeps: `free()` returns memory only from the
top of the heap, and `malloc_trim` gives the rest back. A page under 25 % full is a hole only moving or
regrouping blocks can close; `.sparse.txt` splits each such page's 4096 bytes among its blocks and adds them up by
the sampled blocks' stacks. `MEMPROF_RATE` (default 65536) sets the sampling; a lower rate samples more small
blocks. Samples are spaced at random (exponential gaps), so a program that allocates in a fixed pattern is not
sampled in step with it.

Function names come from the symbol table, so a Release build works; a build with `-g` adds nothing here.
