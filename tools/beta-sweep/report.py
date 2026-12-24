"""Writes the beta sweep's report.md and contact sheets from run.sh's TSV files.

    python3 -I report.py sweep  results.tsv OUT --runs N --bin PATH
    python3 -I report.py memory memory.tsv  OUT --crashed yes|no --peak KB --bin PATH
    python3 -I report.py soak   soak.tsv    OUT --crashed yes|no --url URL --bin PATH
"""

import argparse
import csv
import datetime
import os
import re
import statistics
import subprocess

# Memory targets (TODO.md, plans/pending/zepra-beta.md exit criterion 3), in MB
IDLE_TAB_MB = 80
TEN_SITES_MB = 550  # this beta, background tabs unloaded (owner, 2026-12-24); later: 300
AFTER_CLOSE_MB = 100
SOAK_GROWTH_PCT = 5.0


def read_tsv(path):
    with open(path, newline="", encoding="utf-8") as f:
        return list(csv.DictReader(f, delimiter="\t"))


def mb(kb):
    return f"{int(kb) / 1024:.0f}" if kb else "–"


def secs(ms_values):
    vals = [float(v) for v in ms_values if v]
    return f"{statistics.median(vals) / 1000:.1f}" if vals else "–"


def header(title, binary):
    commit = "unknown"
    try:
        here = os.path.dirname(os.path.abspath(__file__))
        commit = subprocess.run(["git", "-C", here, "rev-parse", "--short", "HEAD"],
                                capture_output=True, text=True, check=True).stdout.strip()
    except (OSError, subprocess.CalledProcessError):
        pass
    build = "unknown"
    cache = os.path.join(os.path.dirname(os.path.dirname(binary)), "CMakeCache.txt")
    try:
        with open(cache, encoding="utf-8") as f:
            for line in f:
                if line.startswith("CMAKE_BUILD_TYPE:"):
                    build = line.split("=", 1)[1].strip() or "unset"
    except OSError:
        pass
    now = datetime.datetime.now().strftime("%Y-%m-%d %H:%M")
    repo = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
    shown = os.path.relpath(binary, repo) if binary.startswith(repo + os.sep) else binary
    return [f"# {title}", "", f"{now}, commit `{commit}`, {build} build (`{shown}`).", ""]


def contact_sheet(rows, path, cols=5, thumb_w=360):
    from PIL import Image, ImageDraw, ImageFont

    thumbs = []
    for row in rows:
        img = None
        if row["capture"] and os.path.exists(row["capture"]):
            try:
                img = Image.open(row["capture"]).convert("RGB")
            except OSError:
                img = None
        thumbs.append((row, img))
    if not thumbs:
        return False
    ratio = 900 / 1440
    for _, img in thumbs:
        if img is not None:
            ratio = img.height / img.width
            break
    thumb_h = int(thumb_w * ratio)
    label_h = 22
    rows_n = (len(thumbs) + cols - 1) // cols
    sheet = Image.new("RGB", (cols * thumb_w + (cols + 1) * 6, rows_n * (thumb_h + label_h) + (rows_n + 1) * 6),
                      (32, 32, 32))
    draw = ImageDraw.Draw(sheet)
    try:
        font = ImageFont.truetype("DejaVuSans.ttf", 14)
    except OSError:
        font = ImageFont.load_default()
    for k, (row, img) in enumerate(thumbs):
        x = 6 + (k % cols) * (thumb_w + 6)
        y = 6 + (k // cols) * (thumb_h + label_h + 6)
        if img is not None:
            sheet.paste(img.resize((thumb_w, thumb_h), Image.LANCZOS), (x, y + label_h))
        else:
            draw.rectangle([x, y + label_h, x + thumb_w - 1, y + label_h + thumb_h - 1], fill=(80, 80, 80))
            draw.text((x + 8, y + label_h + 8), "no frame captured", fill=(230, 230, 230), font=font)
        crashed = row["crashed"] == "yes"
        draw.rectangle([x, y, x + thumb_w - 1, y + label_h - 1], fill=(170, 30, 30) if crashed else (55, 55, 55))
        label = f"{row['index']}. {row['name']}" + ("  CRASH" if crashed else "")
        draw.text((x + 6, y + 3), label, fill=(255, 255, 255), font=font)
    sheet.save(path)
    return True


# "(minor, mark ...": the kind is there from step 1.4e1 on; older logs have none
# "major-mark" is one marking step of a major that marks in steps; its "major" is the final step
GC_PAUSE = re.compile(r"^\[GC\] freed .* in ([0-9.]+) ms \((?:(major-mark|minor|major|full), )?")
PAUSE_P99_MS = 50.0


def gc_pauses(log_paths, kind=None):
    """The pause of each collection in these logs ([GC] lines, ZEPRA_GC_LOG=1), in ms;
    with `kind` ("minor", "major", "major-mark" or "full") only those"""
    pauses = []
    for path in log_paths:
        try:
            with open(path, encoding="utf-8", errors="replace") as f:
                pauses += [float(m.group(1)) for m in map(GC_PAUSE.match, f)
                           if m and (kind is None or m.group(2) == kind)]
        except OSError:
            pass
    return pauses


def percentile(values, pct):
    ordered = sorted(values)
    return ordered[min(len(ordered) - 1, int(len(ordered) * pct / 100.0))]


def pause_summary(pauses):
    if not pauses:
        return "no collection"
    return f"{len(pauses)}, p99 {percentile(pauses, 99):.1f} ms, max {max(pauses):.1f} ms"


def pause_lines(log_paths):
    log_paths = list(log_paths)
    pauses = gc_pauses(log_paths)
    if not pauses:
        return ["GC pauses: none logged (freeing off, or no collection was due).", ""]
    p99 = percentile(pauses, 99)
    lines = [f"GC pauses: {pause_summary(pauses)} (goal: p99 < {PAUSE_P99_MS:.0f} ms on a Release build: "
             f"{'met' if p99 < PAUSE_P99_MS else '**not met**'})."]
    kinds = [(k, gc_pauses(log_paths, k)) for k in ("minor", "major", "major-mark", "full")]
    if any(p for _, p in kinds):
        lines.append("By kind: " + "; ".join(f"{k} {pause_summary(p)}" for k, p in kinds if p) + ".")
    return lines + [""]


def sweep(args):
    rows = read_tsv(args.tsv)
    by_site = {}
    for row in rows:
        by_site.setdefault(int(row["index"]), []).append(row)
    lines = header("Zepra beta sweep", args.bin)
    crashes = [r for r in rows if r["crashed"] == "yes"]
    lines += [f"{len(by_site)} sites, {args.runs} run(s) each; each load with a fresh profile, "
              f"frame captured at 20 s. **{len(crashes)} crash(es).**", ""]
    lines += ["| # | Site | Crashed | Uncaught | Peak RSS (MB) | First paint (s) | Load (s) | GC pauses | Notes |",
              "| --: | :-- | :-- | --: | --: | --: | --: | :-- | :-- |"]
    for index in sorted(by_site):
        site = by_site[index]
        n_crash = sum(r["crashed"] == "yes" for r in site)
        n_nostart = sum(r["crashed"] == "no-start" for r in site)
        crashed = f"**yes ({n_crash}/{len(site)})**" if n_crash else "no"
        if n_nostart:
            crashed += f", did not start {n_nostart}/{len(site)}"
        uncaught = max(int(r["uncaught"] or 0) for r in site)
        peaks = [int(r["peak_kb"]) for r in site if r["peak_kb"]]
        notes = "; ".join(sorted({r["fatal"] for r in site if r["fatal"]}))
        if not any(r["capture"] for r in site):
            notes = "; ".join(filter(None, [notes, "no frame"]))
        lines.append(f"| {index} | [{site[0]['name']}]({site[0]['url']}) | {crashed} | {uncaught} | "
                     f"{mb(max(peaks)) if peaks else '–'} | {secs(r['first_paint_ms'] for r in site)} | "
                     f"{secs(r['load_ms'] for r in site)} | {pause_summary(gc_pauses(r['log'] for r in site))} | "
                     f"{notes} |")
    lines += ["", "Uncaught: the most `Uncaught` lines in one run's log. Peak RSS: the highest `VmHWM` over the runs. "
              "First paint and load: median over the runs, from the last navigation's `ZEPRA_TRACE_LOAD` marks "
              "(– when the mark never came within the run). GC pauses: collections over the runs, "
              "with the 99th percentile and longest pause.", ""]
    lines += pause_lines(r["log"] for r in rows)
    for run in range(1, args.runs + 1):
        run_rows = [r for r in rows if r["run"] == str(run)]
        name = f"sheet-run{run}.png"
        if contact_sheet(run_rows, os.path.join(args.out, name)):
            lines += [f"Run {run}: ![contact sheet, run {run}]({name})", ""]
    write(args.out, lines)


def memory(args):
    rows = read_tsv(args.tsv)
    lines = header("Zepra memory check", args.bin)
    lines += ["| Stage | Site | RSS (MB) |", "| :-- | :-- | --: |"]
    for r in rows:
        lines.append(f"| {r['stage']} | {r['site']} | {mb(r['rss_kb'])} |")
    stage = {r["stage"].split(" (")[0]: r for r in rows}

    def check(label, row, limit):
        if not row or not row["rss_kb"]:
            return f"| {label} | – | < {limit} | not measured |"
        value = int(row["rss_kb"]) / 1024
        return f"| {label} | {value:.0f} | < {limit} | {'met' if value < limit else '**not met**'} |"

    all_open = next((r for r in rows if r["stage"].startswith("all ")), None)
    lines += ["", "| Target | MB | Goal | Result |", "| :-- | --: | --: | :-- |",
              check("One idle tab (new-tab page)", stage.get("1 idle new tab"), IDLE_TAB_MB),
              check("10 sites open", all_open, TEN_SITES_MB),
              check("After closing them", stage.get("tabs closed"), AFTER_CLOSE_MB),
              "", f"Peak RSS over the check: {mb(args.peak)} MB. Crashed: {args.crashed}.", ""]
    lines += pause_lines([args.log] if args.log else [])
    write(args.out, lines)


def soak(args):
    rows = read_tsv(args.tsv)
    lines = header("Zepra idle soak", args.bin)
    lines += [f"`{args.url}` left idle in one tab. Crashed: {args.crashed}.", ""]
    if rows:
        # The page is still settling in its first two minutes: growth is measured from minute 2
        base = rows[min(1, len(rows) - 1)]
        last = rows[-1]
        growth = (int(last["rss_kb"]) - int(base["rss_kb"])) * 100.0 / int(base["rss_kb"])
        verdict = "met" if growth < SOAK_GROWTH_PCT else "**not met**"
        lines += [f"RSS {mb(base['rss_kb'])} MB at minute {base['minute']}, {mb(last['rss_kb'])} MB at minute "
                  f"{last['minute']}: {growth:+.1f} % (goal < {SOAK_GROWTH_PCT:.0f} % over an hour: {verdict}).", ""]
        lines += ["| Minute | RSS (MB) |", "| --: | --: |"]
        lines += [f"| {r['minute']} | {mb(r['rss_kb'])} |" for r in rows]
    else:
        lines += ["No samples: the browser exited in the first minute."]
    lines += [""] + pause_lines([args.log] if args.log else [])
    write(args.out, lines)


def write(out, lines):
    with open(os.path.join(out, "report.md"), "w", encoding="utf-8") as f:
        f.write("\n".join(lines) + "\n")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("mode", choices=["sweep", "memory", "soak"])
    parser.add_argument("tsv")
    parser.add_argument("out")
    parser.add_argument("--runs", type=int, default=1)
    parser.add_argument("--bin", default="")
    parser.add_argument("--crashed", default="no")
    parser.add_argument("--peak", default="")
    parser.add_argument("--url", default="")
    parser.add_argument("--log", default="")
    args = parser.parse_args()
    {"sweep": sweep, "memory": memory, "soak": soak}[args.mode](args)


if __name__ == "__main__":
    main()
