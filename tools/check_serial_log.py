"""Summarize ESP32-S3 serial monitor logs for soak testing and fault triage."""

from __future__ import annotations

import argparse
from pathlib import Path
import re
import statistics
import sys

ANSI_RE = re.compile(r"\x1b\[[0-9;]*[A-Za-z]")
STATUS_RE = re.compile(
    r"status:\s+accepted_signs=(\d+)\s+audio_underruns=(\d+)\s+"
    r"heap_internal=(\d+)\s+dma_largest=(\d+)\s+heap_psram=(\d+)"
)
FRAME_RE = re.compile(r"capture=(\d+)\s+ms\s+infer=(\d+)\s+ms")
FATAL_PATTERNS = [
    ("crash", re.compile(r"Guru Meditation Error|Backtrace:|abort\(\) was called|LoadProhibited|StoreProhibited")),
    ("watchdog", re.compile(r"task_wdt|Task watchdog got triggered")),
    ("infer_fail", re.compile(r"inference failed")),
    ("cam_fail", re.compile(r"capture failed|camera reinit|WAITING FOR CAMERA")),
    ("eval_fail", re.compile(r"rating log unavailable|state document too long")),
    ("secret_leak", re.compile(r"wifi:\s+\S+\s*/\s*\S+")),
]


def percentile(values: list[int], pct: float) -> float:
    if not values:
        return 0.0
    s = sorted(values)
    idx = min(len(s) - 1, max(0, int(round((pct / 100.0) * (len(s) - 1)))))
    return float(s[idx])


def analyze_log_text(text: str) -> dict:
    clean = ANSI_RE.sub("", text)
    lines = clean.splitlines()

    findings: dict[str, list[tuple[int, str]]] = {name: [] for name, _ in FATAL_PATTERNS}
    statuses: list[dict[str, int]] = []
    cap_ms: list[int] = []
    inf_ms: list[int] = []

    for lineno, line in enumerate(lines, 1):
        for name, pat in FATAL_PATTERNS:
            if pat.search(line):
                findings[name].append((lineno, line.strip()[:140]))
        m = STATUS_RE.search(line)
        if m:
            statuses.append({
                "accepted": int(m.group(1)),
                "underruns": int(m.group(2)),
                "heap_int": int(m.group(3)),
                "dma": int(m.group(4)),
                "psram": int(m.group(5)),
            })
        fm = FRAME_RE.search(line)
        if fm:
            cap_ms.append(int(fm.group(1)))
            inf_ms.append(int(fm.group(2)))

    critical_issues: list[str] = []
    for key in ("crash", "watchdog", "infer_fail", "secret_leak"):
        if findings[key]:
            critical_issues.append(f"{key}={len(findings[key])}")

    max_underruns = max((s["underruns"] for s in statuses), default=0)
    if max_underruns > 0:
        critical_issues.append(f"audio_underruns={max_underruns}")

    min_heap_int = min((s["heap_int"] for s in statuses), default=None)
    min_dma = min((s["dma"] for s in statuses), default=None)
    min_psram = min((s["psram"] for s in statuses), default=None)
    heap_drift = (statuses[-1]["heap_int"] - statuses[0]["heap_int"]) if len(statuses) >= 2 else 0
    psram_drift = (statuses[-1]["psram"] - statuses[0]["psram"]) if len(statuses) >= 2 else 0

    return {
        "lines": len(lines),
        "findings": findings,
        "status_count": len(statuses),
        "max_underruns": max_underruns,
        "min_heap_int": min_heap_int,
        "min_dma": min_dma,
        "min_psram": min_psram,
        "heap_drift": heap_drift,
        "psram_drift": psram_drift,
        "frames": len(inf_ms),
        "cap_med": statistics.median(cap_ms) if cap_ms else None,
        "cap_p95": percentile(cap_ms, 95) if cap_ms else None,
        "inf_med": statistics.median(inf_ms) if inf_ms else None,
        "inf_p95": percentile(inf_ms, 95) if inf_ms else None,
        "nn_scratch_safe": bool(min_heap_int is not None and min_dma is not None and min_heap_int >= 96000 and min_dma >= 48000),
        "critical_issues": critical_issues,
        "ok": len(critical_issues) == 0,
    }


def print_report(res: dict, label: str) -> None:
    verdict = "PASS" if res["ok"] else "FAIL"
    print(f"=== SOÁT LOG SERIAL: {label} [{verdict}] ===")
    print(f"Tổng dòng: {res['lines']} | Mẫu status: {res['status_count']} | Mẫu frame: {res['frames']}")
    if res["status_count"] > 0:
        print(
            f"RAM/Audio -> underruns max={res['max_underruns']} | "
            f"heap_int min={res['min_heap_int']} B (trôi {res['heap_drift']:+d} B) | "
            f"dma_largest min={res['min_dma']} B | "
            f"psram min={res['min_psram']} B (trôi {res['psram_drift']:+d} B)"
        )
        scratch_note = "ĐỦ DƯ (có thể thử bật APP_NN_PREFERRED_SCRATCH_BYTES)" if res["nn_scratch_safe"] else "chưa đủ ngưỡng an toàn 96KB/48KB"
        print(f"Độ dư cho ESP-NN scratch nội: {scratch_note}")
    if res["frames"] > 0:
        print(
            f"Tốc độ -> capture: med={res['cap_med']:.0f} ms, p95={res['cap_p95']:.0f} ms | "
            f"infer: med={res['inf_med']:.0f} ms, p95={res['inf_p95']:.0f} ms"
        )
    any_warn = False
    for name, hits in res["findings"].items():
        if hits:
            any_warn = True
            print(f"  [!] {name}: {len(hits)} lần (ví dụ dòng {hits[0][0]}: {hits[0][1]})")
    if not any_warn and res["ok"]:
        print("Không phát hiện crash, watchdog, lỗi camera/infer hay rò mật khẩu.")


def run_self_test() -> None:
    good = "\n".join([
        "\x1b[0;32mI (1200) app_core: frame: raw=A 90% B 5% C 1% | mode TELEX -> top1=A 90% top2=B 5% | capture=18 ms infer=54 ms\x1b[0m",
        "I (1400) app_core: frame: raw=A 91% B 4% C 1% | mode TELEX -> top1=A 91% top2=B 4% | capture=20 ms infer=56 ms",
        "I (15000) app_core: status: accepted_signs=3 audio_underruns=0 heap_internal=132000 dma_largest=65536 heap_psram=6200000",
        "I (30000) app_core: status: accepted_signs=8 audio_underruns=0 heap_internal=131800 dma_largest=65536 heap_psram=6200000",
    ])
    r1 = analyze_log_text(good)
    assert r1["ok"] and r1["nn_scratch_safe"] and r1["frames"] == 2 and r1["inf_med"] == 55.0

    bad = "\n".join([
        "E (5000) app_core: inference failed (consecutive failures=1)",
        "Guru Meditation Error: Core  1 panic'ed (LoadProhibited).",
        "I (15000) app_core: status: accepted_signs=1 audio_underruns=2 heap_internal=50000 dma_largest=16000 heap_psram=6000000",
    ])
    r2 = analyze_log_text(bad)
    assert not r2["ok"] and not r2["nn_scratch_safe"]
    assert r2["max_underruns"] == 2 and len(r2["findings"]["crash"]) == 1
    print("check_serial_log.py self-test passed")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("log_file", nargs="?", type=Path, help="Đường dẫn file log serial")
    ap.add_argument("--self-test", action="store_true", help="Chạy kiểm thử tự động nội bộ")
    args = ap.parse_args()

    if args.self_test:
        run_self_test()
        return 0
    if not args.log_file or not args.log_file.exists():
        ap.error("Cần truyền đường dẫn file log hợp lệ (hoặc dùng --self-test).")

    text = args.log_file.read_text(encoding="utf-8", errors="replace")
    res = analyze_log_text(text)
    print_report(res, args.log_file.name)
    return 0 if res["ok"] else 1


if __name__ == "__main__":
    sys.exit(main())
