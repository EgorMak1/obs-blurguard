"""Run after the production diagnostics CTest, using its most recent archive."""
import csv
import io
import json
from pathlib import Path
import runpy
import zipfile

root = Path(__file__).resolve().parents[1]
compare = runpy.run_path(str(root / "tools/compare-intervals.py"))["compare"]
latest = max((root / "build/production/diagnostics-test").glob("*/*Diagnostics*.zip"),
             key=lambda p: p.stat().st_mtime_ns)
with zipfile.ZipFile(latest) as z:
    assert z.testzip() is None
    assert sorted(z.namelist()) == ["events.csv", "performance.csv", "report.md", "summary.json"]
    for entry in z.namelist():
        content = z.read(entry).decode("utf-8")
        assert not any(token in content.lower() for token in (":\\", ":/", "http", "users/", "password", "stream_key"))
        assert z.read(entry) == (latest.parent / entry).read_bytes()
    summary = json.loads(z.read("summary.json"))
    assert summary["buffer_variant"] == "NV12" and summary["buffer_format"] == "NV12/BGRA8"
    assert summary["lost_events"] == summary["lost_samples"] == 0
    assert summary["analysis_mean_ms"] == 3 and summary["decision_deadlines_missed"] == 1
    assert summary["blurred_frames"] == summary["blocked_results"] == 1
    assert summary["last_settings"]["1"]["model"] == "320n"
    assert summary["last_settings"]["1"]["sensitivity"] == 85
    performance = list(csv.DictReader(io.StringIO(z.read("performance.csv").decode())))
    assert sum(int(row["output_frames"]) for row in performance) == 1

summary["fps"] = 50
summary["last_settings"]["1"].update(lead_ms=20, hold_ms=20)
rows = ["source_id,session_ms,monotonic_ms,capture_monotonic_ms,event,value"]
for t in range(0, 200, 20):
    rows.append(f"1,{t+105},{t+505},{t+500},analysis_result,{2 if t in (40, 140, 160) else 1}")
    rows.append(f"1,{t+2100},{t+2500},{t+500},output,{int(t < 100)}")
labels = [dict(start_ms=40, end_ms=80), dict(start_ms=100, end_ms=120)]
for loss in (0, 1):
    summary["lost_events"] = loss
    with zipfile.ZipFile(io.BytesIO(), "w") as z:
        z.writestr("events.csv", "\n".join(rows))
        z.writestr("summary.json", json.dumps(summary))
        stats = compare(z, labels, "1", 100)
        assert stats["detected"] == 1 and stats["missed"] == 1 - loss and stats["uncertain"] == loss
        assert stats["false_positive_runs"] == 1
        assert stats["exposed_ms"] == stats["excess_blur_ms"] == 20
print("ZIP, privacy, settings, timing, detection, gaps and overlap tests passed")
