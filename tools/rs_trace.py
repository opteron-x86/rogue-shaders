"""Inspect RS_FRAME_TRACE developer captures, including files still being written."""
import argparse
import csv
from collections import defaultdict
from dataclasses import dataclass, field
from pathlib import Path
import math
import time


@dataclass(slots=True)
class Frame:
    number: int
    us: int
    ms: float
    present: float
    draws: int
    dispatches: int
    queries: int
    total: int
    completed: int
    standalone: int
    x: float
    y: float
    z: float
    yaw: float
    reuse: str = "unknown"
    candidates: int = 0
    skipped: int = 0
    passes: dict = field(default_factory=dict)
    count: int = 0
    expected: int = -3
    stages: list = field(default_factory=list)
    residency: tuple = ()
    batches: tuple = ()
    exposure: tuple = ()

    @property
    def valid(self):
        return self.queries == 1 and self.expected == self.count

    @property
    def compiling(self):
        return self.total != self.completed or self.standalone > 0

    def grouped(self):
        groups = {}
        for name, row in self.passes.items():
            add(groups, name.partition('::')[0], row)
        return groups


def add(table, name, row):
    if name in table:
        table[name] = tuple(a + b for a, b in zip(table[name], row))
    else:
        table[name] = row


def frames(stream):
    """Join delayed query records by ID. Yield unresolved frames too, with valid=False."""
    pending = {}
    stages = []
    residency = ()
    batches = ()
    exposure = ()
    for line in stream:
        if not line.endswith(b'\n'):
            break
        cols = line[:-1].decode('utf-8').split('\t')
        kind = cols[0]
        if kind == 'RS1':
            continue
        n = int(cols[1])
        if kind == 'C':
            stages.append((n, cols[2], float(cols[3])))
        elif kind == 'E':
            exposure = (*map(int, cols[1:4]), float(cols[4]))
        elif kind == 'B':
            batches = (*map(int, cols[1:10]), *map(float, cols[10:13]), int(cols[13]),
                       int(cols[14]) if len(cols) > 14 else None)
        elif kind == 'L':
            residency = tuple(map(int, cols[1:]))
        elif kind == 'F':
            # RS has six query slots. Allow extra slack for skipped frames.
            while pending and n - next(iter(pending)) > 64:
                yield pending.pop(next(iter(pending)))
            pending[n] = Frame(n, int(cols[2]), float(cols[3]), float(cols[4]),
                               *map(int, cols[5:11]), *map(float, cols[11:15]), *([cols[15], int(cols[16]), int(cols[17])] if len(cols)>15 else []))
            pending[n].stages = [(label, ms) for frame, label, ms in stages if frame == n]
            stages.clear()
            if residency and residency[0] == n:
                pending[n].residency = residency[1:]
            residency = ()
            if batches and batches[0] == n:
                pending[n].batches = batches[1:]
            batches = ()
            if exposure and exposure[0] == n:
                pending[n].exposure = exposure[1:]
            exposure = ()
        elif n in pending:
            f = pending[n]
            if kind == 'P':
                f.count += 1
                add(f.passes, cols[2], (float(cols[3]), float(cols[4]), int(cols[5]), int(cols[6])))
            elif kind == 'R':
                f.expected = int(cols[2])
    yield from pending.values()


def pct(values, p):
    if not values:
        return 0
    return sorted(values)[max(0, math.ceil(len(values) * p / 100) - 1)]


def costs(fs, by_pass=False):
    """Per-frame means include zeros for inactive passes on resolved frames."""
    good = [f for f in fs if f.valid]
    rows = defaultdict(list)
    for f in good:
        for name, row in (f.passes if by_pass else f.grouped()).items():
            rows[name].append(row)
    for name, data in rows.items():
        gpu, cpu, draws, dispatches = zip(*data)
        n = len(good)
        yield (name, len(gpu), sum(gpu)/n, pct(list(gpu)+[0]*(n-len(gpu)), 95),
               sum(cpu)/n, pct(list(cpu)+[0]*(n-len(cpu)), 95), sum(draws)/n, sum(dispatches)/n)


def recent(path, seconds):
    with path.open('rb') as fp:
        end = fp.seek(0, 2)
        if end > 10_000_000:
            fp.seek(end-10_000_000)
            fp.readline()
        fs = list(frames(fp))
    if not fs:
        return []
    return [f for f in fs if 0.12 <= (fs[-1].us-f.us)/1e6 <= seconds+0.12]


def export(path, dest):
    """Stream frame, pass and CPU stage tables to CSV files."""
    dest.mkdir(parents=True, exist_ok=True)
    with (
        path.open("rb") as fp,
        (dest / "frames.csv").open("w", newline="") as a,
        (dest / "passes.csv").open("w", newline="") as b,
        (dest / "cpu_stages.csv").open("w", newline="") as c,
        (dest / "residency.csv").open("w", newline="") as d,
        (dest / "static_batches.csv").open("w", newline="") as e,
        (dest / "exposure.csv").open("w", newline="") as ex,
    ):
        fw = csv.writer(a)
        pw = csv.writer(b)
        ew = csv.writer(ex)
        ew.writerow("frame state_frame metered_frame luminance".split())
        bw = csv.writer(e)
        bw.writerow("frame candidates alpha_test fading_opaque array_ready batched_slots batched_draws "
                    "draws parent_revision projection max_distance min_pixels cull_hash empty_models".split())
        lw = csv.writer(d)
        lw.writerow("frame models submeshes triangles in_range preparing uploading textures "
                    "missing_diffuse failed evicted last_visible visible_valid".split())
        cw = csv.writer(c)
        cw.writerow("frame stage wall_ms".split())
        fw.writerow('frame unix_us frame_ms present_ms draws dispatches queries total completed standalone '
                    'x y z yaw_radians static_history candidates skipped timed expected valid'.split())
        pw.writerow('frame pass gpu_ms cpu_ms draws dispatches'.split())
        for f in frames(fp):
            fw.writerow([f.number, f.us, f.ms, f.present, f.draws, f.dispatches, f.queries,
                         f.total, f.completed, f.standalone, f.x, f.y, f.z, f.yaw,
                         f.reuse, f.candidates, f.skipped, f.count, f.expected, int(f.valid)])
            cw.writerows([f.number, label, ms] for label, ms in f.stages)
            if f.exposure:
                ew.writerow((f.number, *f.exposure))
            if f.batches:
                bw.writerow((f.number, *f.batches))
            if f.residency:
                lw.writerow((f.number, *f.residency))
            if f.valid:
                pw.writerows([f.number, name, *row] for name, row in f.passes.items())


def show(fs, by_pass):
    if not fs:
        print("Waiting for frames")
        return
    f = fs[-1]
    ms = [x.ms for x in fs]
    print(f"\nFrame {f.number}   {len(fs)} frames   {sum(x.valid for x in fs)} complete pass samples")
    print(f"Median {pct(ms,50):.2f} ms   p95 {pct(ms,95):.2f}   p99 {pct(ms,99):.2f}"
          f"   worst {max(ms):.2f}   {sum(x.compiling for x in fs)} compiling")
    print(f"Last frame   {f.draws} draws   {f.dispatches} dispatches   {f.present:.2f} ms in Present"
          f"   static visibility history {f.reuse}")
    print(f"{'GPU':>8} {'p95':>8} {'CPU':>8} {'p95':>8} {'draws':>8} {'dispatch':>9} {'frames':>7}   name")
    for name, count, gpu, gp95, cpu, cp95, draws, dispatches in sorted(costs(fs, by_pass), key=lambda r:-r[2]):
        print(f"{gpu:8.3f} {gp95:8.3f} {cpu:8.3f} {cp95:8.3f} {draws:8.1f} {dispatches:9.1f} {count:7}   {name}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('path', type=Path, nargs='?', default=Path('RS-frames.tsv'))
    parser.add_argument('--watch', action='store_true', help='refresh every two seconds')
    parser.add_argument('--passes', action='store_true', help='show individual passes')
    parser.add_argument('--export', type=Path, help='export the entire trace to a directory and exit')
    args = parser.parse_args()
    if args.export:
        export(args.path, args.export)
        return
    while True:
        show(recent(args.path, 5), args.passes)
        if not args.watch:
            break
        time.sleep(2)


if __name__ == '__main__':
    main()
