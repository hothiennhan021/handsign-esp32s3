"""Analyze one or more danhgia_*.zip files exported from the ESP32-S3 Web UI.

Features:
- Buckets every Sai rating into root causes: MODEL, GATE, MODE, NONE_FP.
- Checks 96x96 grayscale brightness/contrast to flag lighting or framing issues.
- Generates a self-contained single-file HTML report (embedded thumbnails, no unzip needed).
- Optionally exports verified 320x240 OV3660 camera JPEGs into bo_sung_*.zip for retraining.
"""

from __future__ import annotations

import argparse
import base64
from collections import Counter, defaultdict
from datetime import datetime
import glob
import hashlib
import html
import io
import json
import os
from pathlib import Path
import re
import sys
import tempfile
import webbrowser
import zipfile

import numpy as np
from PIL import Image

NONE_LABEL = "NONE"
EXPECTED_CAM_SIZE = (320, 240)
EXPECTED_MODEL_SIZE = (96, 96)

BUCKET_META = {
    "MODEL": ("MODEL SAI", "b-model", "Nhầm ngay từ điểm raw của model -> ưu tiên lấy ảnh sai vào bo_sung_*.zip để train bù."),
    "GATE": ("KẸT BỘ LỌC", "b-gate", "Raw đã đúng nhưng bị kẹt ngưỡng EMA 55% / cách hạng 2 12% / giữ 800 ms -> kiểm tra tư thế ổn định hoặc nới nhẹ sign_filter."),
    "MODE": ("LỌC CHẾ ĐỘ", "b-mode", "Raw đúng nhưng bị lọc/gộp theo chế độ -> kiểm tra chế độ đang bật và cặp D/1, W/6, O/0, F/9, 2/V/U/R/K."),
    "NONE_FP": ("NHẬN NHẦM NỀN", "b-none", "Không có tay nhưng board vẫn đoán ra ký hiệu -> kiểm tra nền sau khung vàng và tăng mẫu NONE."),
}


def fold_ascii(text: str) -> str:
    text = text.replace("Đ", "D").replace("đ", "d")
    import unicodedata
    norm = unicodedata.normalize("NFD", text)
    cleaned = re.sub(r"[^A-Za-z0-9_-]", "", norm)
    return cleaned or "kit"


def mean_raw_top1(event: dict, labels: list[str]) -> tuple[str, list[tuple[str, float]]]:
    frames = event.get("frames") or []
    if not frames or not labels:
        return NONE_LABEL, []
    raw_scale = float(event.get("_raw_scale", 1.0 / 256.0))
    sums = np.zeros(len(labels), dtype=np.float64)
    count = 0
    for f in frames:
        raw = f.get("raw")
        if raw and len(raw) == len(labels):
            sums += np.asarray(raw, dtype=np.float64)
            count += 1
    if count == 0:
        return NONE_LABEL, []
    means = (sums / count) * raw_scale * 100.0
    order = np.argsort(-means)
    top3 = [(labels[int(i)], round(float(means[int(i)]), 1)) for i in order[:3]]
    return labels[int(order[0])], top3


def classify_failure(event: dict, labels: list[str]) -> tuple[str, list[tuple[str, float]]]:
    expected = event.get("expected", "")
    recognized = event.get("recognized", NONE_LABEL)
    accepted = event.get("accepted")
    raw_top1, top3 = mean_raw_top1(event, labels)
    if expected == NONE_LABEL:
        return "NONE_FP", top3
    if recognized == expected and accepted != expected:
        return "GATE", top3
    if raw_top1 == expected and recognized != expected:
        return "MODE", top3
    if raw_top1 == expected:
        return "GATE", top3
    return "MODEL", top3


def inspect_gray_png(png_bytes: bytes | None) -> tuple[float | None, float | None, list[str]]:
    if not png_bytes:
        return None, None, []
    try:
        with Image.open(io.BytesIO(png_bytes)) as im:
            arr = np.asarray(im.convert("L"), dtype=np.float32)
    except Exception:
        return None, None, ["PNG_CORRUPT"]
    mean_v = float(arr.mean())
    std_v = float(arr.std())
    flags: list[str] = []
    if mean_v < 45.0:
        flags.append("TỐI")
    elif mean_v > 220.0:
        flags.append("CHÓI")
    if std_v < 18.0:
        flags.append("ÍT TƯƠNG PHẢN")
    return round(mean_v, 1), round(std_v, 1), flags


def load_zip_events(zip_paths: list[Path]) -> tuple[list[dict], list[dict]]:
    all_events: list[dict] = []
    sessions: list[dict] = []
    for zp in zip_paths:
        with zipfile.ZipFile(zp, "r") as zf:
            names = set(zf.namelist())
            session = json.loads(zf.read("session.json").decode("utf-8")) if "session.json" in names else {}
            sessions.append({"file": zp.name, "session": session})
            boots = session.get("boots") or {}
            default_labels = session.get("labels") or []
            default_scale = float(session.get("raw_scale", 1.0 / 256.0))
            if "events.jsonl" not in names:
                raise ValueError(f"{zp.name}: missing events.jsonl")
            for raw_line in zf.read("events.jsonl").decode("utf-8").splitlines():
                line = raw_line.strip()
                if not line:
                    continue
                ev = json.loads(line)
                boot = ev.get("boot", "")
                bmeta = boots.get(boot, session)
                ev["_zip"] = zp.name
                ev["_labels"] = bmeta.get("labels") or default_labels
                ev["_raw_scale"] = float(bmeta.get("raw_scale", default_scale))
                ev["_img_bytes"] = {}
                for im in ev.get("images") or []:
                    for key in ("model_png", "camera_jpg"):
                        rel = im.get(key)
                        if rel and rel in names:
                            ev["_img_bytes"][rel] = zf.read(rel)
                all_events.append(ev)
    return all_events, sessions


def analyze(events: list[dict]) -> dict:
    total = len(events)
    right = sum(1 for e in events if e.get("verdict") == "dung")
    wrong = total - right
    buckets: Counter[str] = Counter()
    per_label: dict[str, dict] = defaultdict(lambda: {"ok": 0, "fail": 0, "conf": Counter()})
    per_tester: dict[str, dict] = defaultdict(lambda: {"ok": 0, "fail": 0})
    light_flags: Counter[str] = Counter()
    failures: list[dict] = []

    for idx, ev in enumerate(events, 1):
        expected = ev.get("expected", "")
        recognized = ev.get("recognized", NONE_LABEL)
        accepted = ev.get("accepted")
        tester = ev.get("tester", "unknown")
        is_ok = ev.get("verdict") == "dung"

        per_tester[tester]["ok" if is_ok else "fail"] += 1
        per_label[expected]["ok" if is_ok else "fail"] += 1

        if not is_ok:
            reason = f"{expected} (chưa chấp nhận)" if recognized == expected and accepted != expected else recognized
            per_label[expected]["conf"][reason] += 1
            bucket, top3 = classify_failure(ev, ev["_labels"])
            buckets[bucket] += 1

            best_img = None
            for im in ev.get("images") or []:
                if "best" in (im.get("roles") or []) or im.get("role") == "best":
                    best_img = im
                    break
            if best_img is None and ev.get("images"):
                best_img = ev["images"][0]

            png_bytes = ev["_img_bytes"].get(best_img["model_png"]) if best_img and best_img.get("model_png") else None
            mean_v, std_v, flags = inspect_gray_png(png_bytes)
            for fl in flags:
                light_flags[fl] += 1

            failures.append({
                "idx": idx,
                "event": ev,
                "bucket": bucket,
                "raw_top3": top3,
                "mean_luma": mean_v,
                "std_luma": std_v,
                "light_flags": flags,
            })

    advice = "Tất cả lần thử đều đạt!"
    if wrong > 0:
        top_b, _ = buckets.most_common(1)[0]
        advice = BUCKET_META[top_b][2]

    return {
        "total": total,
        "right": right,
        "wrong": wrong,
        "buckets": buckets,
        "per_label": per_label,
        "per_tester": per_tester,
        "light_flags": light_flags,
        "failures": failures,
        "advice": advice,
    }


def data_uri(mime: str, blob: bytes | None) -> str:
    if not blob:
        return ""
    return f"data:{mime};base64,{base64.b64encode(blob).decode('ascii')}"


def render_html(summary: dict, zip_names: list[str]) -> str:
    esc = html.escape
    total, right, wrong = summary["total"], summary["right"], summary["wrong"]
    rate = f"{(right * 100.0 / total):.1f}%" if total else "-"
    b = summary["buckets"]

    tester_rows = []
    for t, st in sorted(summary["per_tester"].items()):
        tot_t = st["ok"] + st["fail"]
        rt = f"{(st['ok'] * 100.0 / tot_t):.1f}%" if tot_t else "-"
        tester_rows.append(f"<tr><td><b>{esc(t)}</b></td><td>{st['ok']}</td><td>{st['fail']}</td><td>{rt}</td></tr>")

    label_items = []
    for lbl, st in summary["per_label"].items():
        tot_l = st["ok"] + st["fail"]
        acc = st["ok"] / tot_l if tot_l else 1.0
        conf = ", ".join(f"{k} ×{v}" for k, v in st["conf"].most_common()) or "-"
        label_items.append((acc, -st["fail"], lbl, st["ok"], st["fail"], conf))
    label_items.sort()
    label_rows = [
        f"<tr><td><b>{esc(lbl)}</b></td><td>{ok}</td><td>{fl}</td>"
        f"<td>{(ok * 100.0 / (ok + fl)):.1f}%</td><td>{esc(conf)}</td></tr>"
        for _, _, lbl, ok, fl, conf in label_items
    ]

    cards = []
    for item in summary["failures"]:
        ev = item["event"]
        tag, css, _ = BUCKET_META[item["bucket"]]
        top3_s = ", ".join(f"{k} {v}%" for k, v in item["raw_top3"]) or "-"
        luma_s = ""
        if item["mean_luma"] is not None:
            fl_s = (" · ⚠ " + ", ".join(item["light_flags"])) if item["light_flags"] else ""
            luma_s = f" | Ảnh 96×96: sáng={item['mean_luma']}, std={item['std_luma']}{fl_s}"
        figs = []
        for im in ev.get("images") or []:
            mp = im.get("model_png")
            cj = im.get("camera_jpg")
            m_uri = data_uri("image/png", ev["_img_bytes"].get(mp)) if mp else ""
            c_uri = data_uri("image/jpeg", ev["_img_bytes"].get(cj)) if cj else ""
            roles = "+".join(im.get("roles") or [im.get("role", "")])
            figs.append(
                "<figure>"
                + (f'<img class="m" src="{m_uri}" alt="96x96">' if m_uri else "")
                + (f'<img class="c" src="{c_uri}" alt="camera">' if c_uri else "")
                + f"<figcaption>{esc(roles)} (sq {im.get('seq')})</figcaption></figure>"
            )
        rec_label = ev.get("recognized", NONE_LABEL)
        if rec_label == ev.get("expected") and ev.get("accepted") != ev.get("expected"):
            rec_label = f"{rec_label} (chưa chấp nhận)"
        cards.append(
            f'<div class="card"><div class="ch"><span class="badge {css}">{esc(tag)}</span>'
            f'<b>#{item["idx"]} {esc(str(ev.get("expected", "")))} → {esc(str(rec_label))}</b>'
            f'<span class="meta">{esc(str(ev.get("mode", "")))} · {esc(str(ev.get("tester", "")))} · {esc(ev["_zip"])}</span></div>'
            f'<div class="diag">Raw trung bình top-3: {esc(top3_s)}{esc(luma_s)}</div>'
            f'<div class="figs">{"".join(figs)}</div></div>'
        )

    cards_html = "".join(cards) if cards else '<p class="ok">Không có ca sai nào.</p>'
    return f"""<!doctype html><html lang="vi"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Phân tích đánh giá CE340 ({len(zip_names)} ZIP)</title><style>
body{{font-family:Arial,sans-serif;background:#0f1412;color:#e8efe9;margin:0;padding:18px;line-height:1.4}}
h1,h2{{color:#7fd1b0;margin:14px 0 8px}}h1{{font-size:22px;margin-top:0}}h2{{font-size:17px}}
.kpis{{display:flex;flex-wrap:wrap;gap:10px;margin:12px 0}}.kpi{{background:#1a2320;padding:10px 14px;border-radius:8px;min-width:110px}}
.kpi b{{font-size:20px;display:block}}.tip{{background:#1d2b24;border-left:4px solid #ffd166;padding:10px 12px;border-radius:6px;margin:10px 0}}
table{{border-collapse:collapse;width:100%;max-width:860px;background:#1a2320;border-radius:8px;overflow:hidden;margin-bottom:12px}}
th,td{{padding:7px 10px;border-bottom:1px solid #26352f;text-align:left;font-size:14px}}th{{background:#24312c}}
.card{{background:#1a2320;border-radius:10px;padding:12px;margin:12px 0}}.ch{{display:flex;flex-wrap:wrap;gap:8px;align-items:center}}
.meta{{color:#9fb3a8;font-size:13px;margin-left:auto}}.diag{{color:#cbd8d1;font-size:13px;margin:6px 0 8px}}
.badge{{font-size:12px;font-weight:bold;padding:3px 8px;border-radius:6px;color:#0f1412}}
.b-model{{background:#ff7b72}}.b-gate{{background:#ffd166}}.b-mode{{background:#79c0ff}}.b-none{{background:#d2a8ff}}
.figs{{display:flex;flex-wrap:wrap;gap:12px}}figure{{margin:0;background:#121916;padding:8px;border-radius:8px;text-align:center}}
img.m{{width:96px;height:96px;image-rendering:pixelated;border-radius:4px;vertical-align:top;margin-right:6px}}
img.c{{height:96px;border-radius:4px;vertical-align:top}}figcaption{{font-size:12px;color:#9fb3a8;margin-top:4px}}
.sub{{color:#9fb3a8;font-size:13px}}.ok{{color:#7fd1b0}}
</style></head><body>
<h1>Phân tích đánh giá CE340 ({len(zip_names)} tệp ZIP)</h1>
<div class="sub">Nguồn: {esc(", ".join(zip_names))} · Tạo lúc: {datetime.now().strftime("%Y-%m-%d %H:%M:%S")}</div>
<div class="kpis">
<div class="kpi"><span>Tổng thử</span><b>{total}</b></div>
<div class="kpi"><span>Đúng</span><b class="ok">{right}</b></div>
<div class="kpi"><span>Sai</span><b style="color:#ff7b72">{wrong}</b></div>
<div class="kpi"><span>Tỉ lệ đúng</span><b>{rate}</b></div>
<div class="kpi"><span>Model sai</span><b>{b["MODEL"]}</b></div>
<div class="kpi"><span>Kẹt bộ lọc</span><b>{b["GATE"]}</b></div>
<div class="kpi"><span>Lọc chế độ</span><b>{b["MODE"]}</b></div>
<div class="kpi"><span>Nhầm nền</span><b>{b["NONE_FP"]}</b></div>
</div>
<div class="tip">{esc(summary["advice"])}</div>
<h2>Theo người thử</h2>
<table><thead><tr><th>Người thử</th><th>Đúng</th><th>Sai</th><th>Tỉ lệ</th></tr></thead><tbody>{"".join(tester_rows)}</tbody></table>
<h2>Theo ký hiệu (yếu nhất lên đầu)</h2>
<table><thead><tr><th>Ký hiệu</th><th>Đúng</th><th>Sai</th><th>Tỉ lệ</th><th>Nhầm thành</th></tr></thead><tbody>{"".join(label_rows)}</tbody></table>
<h2>Chi tiết các lần Sai ({wrong})</h2>
{cards_html}
</body></html>
"""


def export_supp_zip(
    events: list[dict],
    out_zip: Path,
    only_labels: set[str] | None = None,
    include_ok: bool = False,
    include_wrong_role: bool = False,
) -> dict:
    """Export verified 320x240 OV3660 camera JPEGs into a Colab-ready bo_sung_*.zip."""
    out_zip.parent.mkdir(parents=True, exist_ok=True)
    seen_md5: set[str] = set()
    exported = 0
    skipped_bad = 0
    skipped_dup = 0
    per_label: Counter[str] = Counter()

    roles_want = {"best", "wrong"} if include_wrong_role else {"best"}
    tmp_path = out_zip.with_suffix(".zip.tmp")
    try:
        with zipfile.ZipFile(tmp_path, "w", compression=zipfile.ZIP_STORED) as zout:
            for ev in events:
                if not include_ok and ev.get("verdict") != "sai":
                    continue
                expected = ev.get("expected", "")
                if not expected or (only_labels and expected not in only_labels):
                    continue
                who = fold_ascii(ev.get("tester", "kit"))
                boot = re.sub(r"[^0-9a-fA-F]", "", str(ev.get("boot", ""))) or "0000"
                for im in ev.get("images") or []:
                    im_roles = set(im.get("roles") or ([im.get("role")] if im.get("role") else []))
                    if not (im_roles & roles_want):
                        continue
                    cj = im.get("camera_jpg")
                    jpg_bytes = ev["_img_bytes"].get(cj) if cj else None
                    if not jpg_bytes:
                        skipped_bad += 1
                        continue
                    try:
                        with Image.open(io.BytesIO(jpg_bytes)) as pil_im:
                            pil_im.load()
                            if pil_im.size != EXPECTED_CAM_SIZE:
                                skipped_bad += 1
                                continue
                    except Exception:
                        skipped_bad += 1
                        continue
                    digest = hashlib.md5(jpg_bytes).hexdigest()
                    if digest in seen_md5:
                        skipped_dup += 1
                        continue
                    seen_md5.add(digest)
                    seq = im.get("seq", 0)
                    fname = f"{expected}_{who}_b{boot}_sq{seq}.jpg"
                    zout.writestr(fname, jpg_bytes)
                    exported += 1
                    per_label[expected] += 1
        os.replace(tmp_path, out_zip)
    except Exception:
        if tmp_path.exists():
            tmp_path.unlink()
        raise

    return {
        "out": str(out_zip),
        "exported": exported,
        "skipped_bad": skipped_bad,
        "skipped_dup": skipped_dup,
        "per_label": dict(per_label),
    }


def print_console_summary(summary: dict, zip_names: list[str]) -> None:
    total, right, wrong = summary["total"], summary["right"], summary["wrong"]
    rate = f"{(right * 100.0 / total):.1f}%" if total else "-"
    b = summary["buckets"]
    print(f"=== PHÂN TÍCH ĐÁNH GIÁ ({len(zip_names)} ZIP) ===")
    print(f"Tổng: {total} | Đúng: {right} | Sai: {wrong} | Tỉ lệ: {rate}")
    print(
        f"Phân loại lỗi -> MODEL SAI: {b['MODEL']} | KẸT BỘ LỌC: {b['GATE']} | "
        f"LỌC CHẾ ĐỘ: {b['MODE']} | NHẦM NỀN: {b['NONE_FP']}"
    )
    if summary["light_flags"]:
        lf = ", ".join(f"{k}: {v}" for k, v in summary["light_flags"].most_common())
        print(f"Cảnh báo ánh sáng/ảnh 96x96 -> {lf}")
    print(f"Khuyến nghị: {summary['advice']}")

    worst = []
    for lbl, st in summary["per_label"].items():
        if st["fail"] > 0:
            tot = st["ok"] + st["fail"]
            conf = ", ".join(f"{k} x{v}" for k, v in st["conf"].most_common(3))
            worst.append((st["ok"] / tot, -st["fail"], lbl, st["ok"], st["fail"], conf))
    worst.sort()
    if worst:
        print("\nTop lớp cần chú ý:")
        for acc, _, lbl, ok, fl, conf in worst[:10]:
            print(f"  {lbl:<12} {ok:>2}/{ok + fl:<2} ({acc * 100:5.1f}%)  nhầm: {conf}")


def run_self_test() -> None:
    """Verify analysis, XSS escaping, brightness check, and 320x240 bo_sung export on synthetic ZIP."""
    with tempfile.TemporaryDirectory(prefix="eval-analyze-test-") as td:
        tdir = Path(td)
        zpath = tdir / "danhgia_test_20261210_1000.zip"
        png_buf = io.BytesIO()
        Image.fromarray(np.full((96, 96), 25, dtype=np.uint8), mode="L").save(png_buf, format="PNG")
        png_bytes = png_buf.getvalue()

        jpg_ok_buf = io.BytesIO()
        Image.fromarray(np.full((240, 320, 3), 120, dtype=np.uint8), mode="RGB").save(jpg_ok_buf, format="JPEG")
        jpg_ok = jpg_ok_buf.getvalue()

        jpg_bad_buf = io.BytesIO()
        Image.fromarray(np.full((120, 160, 3), 120, dtype=np.uint8), mode="RGB").save(jpg_bad_buf, format="JPEG")
        jpg_bad = jpg_bad_buf.getvalue()

        labels = ["R", "U", "D", "1", "NONE"]
        session = {
            "tester": "An<script>",
            "labels": labels,
            "raw_scale": 1.0 / 256.0,
            "boots": {"abcd1234": {"labels": labels, "raw_scale": 1.0 / 256.0}},
        }
        events = [
            {
                "id": 1, "verdict": "sai", "tester": "An<script>", "expected": "R", "recognized": "U",
                "accepted": "U", "mode": "Tiếng Việt (Telex)", "boot": "abcd1234",
                "frames": [{"raw": [20, 200, 5, 5, 5]}],
                "images": [{"role": "best", "roles": ["best"], "seq": 10, "model_png": "images/1.png", "camera_jpg": "images/1.jpg"}],
            },
            {
                "id": 2, "verdict": "sai", "tester": "An<script>", "expected": "R", "recognized": "R",
                "accepted": None, "mode": "Tiếng Việt (Telex)", "boot": "abcd1234",
                "frames": [{"raw": [180, 30, 5, 5, 5]}],
                "images": [{"role": "best", "roles": ["best"], "seq": 11, "model_png": "images/2.png", "camera_jpg": "images/2.jpg"}],
            },
            {
                "id": 3, "verdict": "sai", "tester": "An<script>", "expected": "1", "recognized": "D",
                "accepted": "D", "mode": "Tiếng Việt (Telex)", "boot": "abcd1234",
                "frames": [{"raw": [5, 5, 10, 210, 5]}],
                "images": [{"role": "best", "roles": ["best"], "seq": 12, "model_png": "images/3.png", "camera_jpg": "images/3.jpg"}],
            },
            {
                "id": 4, "verdict": "sai", "tester": "An<script>", "expected": "NONE", "recognized": "R",
                "accepted": "R", "mode": "Tiếng Việt (Telex)", "boot": "abcd1234",
                "frames": [{"raw": [190, 10, 5, 5, 10]}],
                "images": [],
            },
            {
                "id": 5, "verdict": "dung", "tester": "Nguyên", "expected": "U", "recognized": "U",
                "accepted": "U", "mode": "Tiếng Việt (Telex)", "boot": "abcd1234",
                "frames": [{"raw": [10, 220, 5, 5, 5]}],
                "images": [],
            },
        ]
        with zipfile.ZipFile(zpath, "w") as zf:
            zf.writestr("session.json", json.dumps(session))
            zf.writestr("events.jsonl", "\n".join(json.dumps(e) for e in events) + "\n")
            zf.writestr("images/1.png", png_bytes)
            zf.writestr("images/2.png", png_bytes)
            zf.writestr("images/3.png", png_bytes)
            zf.writestr("images/1.jpg", jpg_ok)
            zf.writestr("images/2.jpg", jpg_ok)   # duplicate md5 of 1.jpg
            zf.writestr("images/3.jpg", jpg_bad)  # wrong dimensions (160x120)

        loaded, _ = load_zip_events([zpath])
        summary = analyze(loaded)
        assert summary["total"] == 5 and summary["right"] == 1 and summary["wrong"] == 4
        assert summary["buckets"] == Counter({"MODEL": 1, "GATE": 1, "MODE": 1, "NONE_FP": 1})
        assert summary["light_flags"]["TỐI"] == 3

        doc = render_html(summary, [zpath.name])
        assert "<script>" not in doc, "XSS escaping failed"
        assert "An&lt;script&gt;" in doc
        assert "data:image/png;base64," in doc

        supp_out = tdir / "bo_sung_test.zip"
        exp = export_supp_zip(loaded, supp_out)
        assert exp["exported"] == 1, f"expected 1 valid unique 320x240 JPEG, got {exp}"
        assert exp["skipped_dup"] == 1
        assert exp["skipped_bad"] == 1
        with zipfile.ZipFile(supp_out, "r") as zf:
            names = zf.namelist()
            assert names == ["R_Anscript_babcd1234_sq10.jpg"], names
    print("analyze_eval_zip.py self-test passed")


def resolve_inputs(patterns: list[str]) -> list[Path]:
    paths: list[Path] = []
    for pat in patterns:
        matched = [Path(p) for p in glob.glob(pat)]
        if matched:
            paths.extend(matched)
        else:
            p = Path(pat)
            if p.exists():
                paths.append(p)
            else:
                raise FileNotFoundError(f"Không tìm thấy tệp ZIP: {pat}")
    unique = sorted(set(p.resolve() for p in paths), key=lambda p: p.stat().st_mtime)
    if not unique:
        raise FileNotFoundError("Không có tệp danhgia_*.zip nào để phân tích.")
    return unique


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("zips", nargs="*", help="Đường dẫn tới một hoặc nhiều tệp danhgia_*.zip")
    ap.add_argument("--html", type=Path, help="Đường dẫn lưu báo cáo HTML tổng hợp")
    ap.add_argument("--open", action="store_true", help="Tự mở báo cáo HTML trên trình duyệt")
    ap.add_argument("--export-supp", type=Path, help="Xuất ảnh camera 320x240 hợp lệ sang bo_sung_*.zip")
    ap.add_argument("--labels", help="Chỉ xuất các nhãn chỉ định khi dùng --export-supp (vd: R,4,B,U,E,N)")
    ap.add_argument("--include-ok", action="store_true", help="Gồm cả ca Đúng khi xuất --export-supp")
    ap.add_argument("--include-wrong-role", action="store_true", help="Gồm thêm ảnh vai trò wrong khi xuất --export-supp")
    ap.add_argument("--self-test", action="store_true", help="Chạy kiểm thử tự động nội bộ")
    args = ap.parse_args()

    if args.self_test:
        run_self_test()
        return 0
    if not args.zips:
        ap.error("Cần truyền ít nhất 1 tệp danhgia_*.zip (hoặc dùng --self-test).")

    zip_paths = resolve_inputs(args.zips)
    events, _ = load_zip_events(zip_paths)
    summary = analyze(events)
    print_console_summary(summary, [p.name for p in zip_paths])

    if args.html or args.open:
        html_path = args.html or (zip_paths[-1].parent / f"report_eval_{datetime.now().strftime('%Y%m%d_%H%M%S')}.html")
        html_path.parent.mkdir(parents=True, exist_ok=True)
        html_path.write_text(render_html(summary, [p.name for p in zip_paths]), encoding="utf-8")
        print(f"\nĐã tạo báo cáo HTML: {html_path}")
        if args.open:
            webbrowser.open(html_path.resolve().as_uri())

    if args.export_supp:
        only = {s.strip() for s in args.labels.split(",") if s.strip()} if args.labels else None
        res = export_supp_zip(
            events,
            args.export_supp,
            only_labels=only,
            include_ok=args.include_ok,
            include_wrong_role=args.include_wrong_role,
        )
        print(
            f"\nĐã xuất gói train bù: {res['out']} -> {res['exported']} ảnh 320x240 hợp lệ "
            f"(bỏ trùng: {res['skipped_dup']}, bỏ lỗi/sai cỡ: {res['skipped_bad']})"
        )
        if res["per_label"]:
            print("Phân bố theo nhãn:", ", ".join(f"{k}:{v}" for k, v in sorted(res["per_label"].items())))
    return 0


if __name__ == "__main__":
    sys.exit(main())
