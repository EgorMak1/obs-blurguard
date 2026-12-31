"""Compare a single fixed-mode, normal-speed session against annotated capture intervals."""
import argparse
import csv
import io
import json
import math
import zipfile
from bisect import bisect_right


def compare(archive, labels, source, start):
    summary = json.loads(archive.read("summary.json"))
    cfg = summary["last_settings"][source]
    if cfg["mode"] != 0:
        raise ValueError("Select an automatic-mode source")
    spans = sorted((float(r["start_ms"]), float(r["end_ms"])) for r in labels)
    if not spans or not math.isfinite(start):
        raise ValueError("Need labels and a finite start time")
    allowed = []
    end = 0
    for a, b in spans:
        if not (end <= a < b and math.isfinite(b)):
            raise ValueError("Labels must be finite, non-negative and non-overlapping")
        end = b
        left, right = a - cfg["lead_ms"], b + cfg["hold_ms"]
        if allowed and left <= allowed[-1][1]:
            allowed[-1] = (allowed[-1][0], right)
        else:
            allowed.append((left, right))

    def overlap(ranges, left, right):
        i = max(0, bisect_right(ranges, (left, math.inf)) - 1)
        while i < len(ranges) and ranges[i][0] < right:
            a, b = ranges[i]
            yield i, max(0, min(b, right) - max(a, left))
            i += 1

    hits = set()
    covered = [a for a, _ in spans]
    exposed = excess = unknown = 0.
    false_runs = results = outputs = 0
    false = False
    previous = options = None
    fps = summary.get("fps") or 60
    with archive.open("events.csv") as f:
        for row in csv.DictReader(io.TextIOWrapper(f, encoding="utf-8-sig")):
            if row["source_id"] != source:
                continue
            kind, value = row["event"], int(row["value"])
            if kind == "settings":
                new = value, row["detail"]
                if options is not None and options != new:
                    raise ValueError("Settings changed during the session")
                options = new
            if kind not in ("output", "analysis_result"):
                continue
            now = float(row["session_ms"]) - start
            capture = row["capture_monotonic_ms"]
            t = now - (float(row["monotonic_ms"]) - float(capture) if capture else cfg["delay_ms"])
            if kind == "analysis_result":
                if not capture or value not in (1, 2):
                    continue
                results += 1
                idx = bisect_right(spans, (t, math.inf)) - 1
                inside = idx >= 0 and t < spans[idx][1]
                if value == 2 and inside:
                    hits.add(idx)
                outside = value == 2 and not inside
                false_runs += outside and not false
                false = outside
                continue
            outputs += 1
            if previous:
                last, pos, presentation = previous
                dt = now - last
                if dt < 0:
                    raise ValueError("Non-monotonic output timestamps")
                if dt > 3 * 1000 / fps:
                    unknown += dt
                else:
                    for idx, ms in overlap(spans, pos, pos + dt):
                        if pos <= covered[idx] + 0.001:
                            covered[idx] = max(covered[idx], pos + dt)
                        if presentation in (0, 3):
                            exposed += ms
                    if presentation == 1:
                        excess += max(0., dt - sum(ms for _, ms in overlap(allowed, pos, pos + dt)))
            previous = now, t, value
    if outputs < 2:
        raise ValueError("Need at least two output frames")
    incomplete = {i for i, (a, b) in enumerate(spans) if covered[i] + 0.001 < b}
    if summary["lost_events"] or unknown:
        incomplete.update(range(len(spans)))
    missed = set(range(len(spans))) - hits - incomplete
    return dict(detected=len(hits), missed=len(missed), uncertain=len(incomplete - hits),
                false_positive_runs=false_runs, exposed_ms=round(exposed, 3),
                excess_blur_ms=round(excess, 3), unknown_output_ms=round(unknown, 3),
                analyzed_results=results, lost_events=summary["lost_events"])


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("zip")
    parser.add_argument("labels")
    parser.add_argument("--source", required=True, help="numeric source_id")
    parser.add_argument("--start-ms", type=float, required=True, help="session_ms at capture of material time zero")
    args = parser.parse_args()
    with zipfile.ZipFile(args.zip) as archive, open(args.labels, encoding="utf-8-sig", newline="") as labels:
        print(json.dumps(compare(archive, csv.DictReader(labels), args.source, args.start_ms), indent=2))
