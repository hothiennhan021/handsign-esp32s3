#!/usr/bin/env python3
"""Verify and optionally deploy a Kaggle/Colab model bundle (ketqua_*.zip, folder, or model_data.h) to app/inc/model_data.h.

Pure Python stdlib. Dry-run verification by default; pass --apply to atomically install model_data.h.
Checks:
  1. result.json schema, input quantization bounds (scale in [0.95, 1.05], zero_point in [-128, -120]),
     and exact 38-class label ordering matching the firmware.
  2. model_data.h macros (MODEL_IMG, MODEL_CHANNELS (1 gray / 3 RGB, default 1), MODEL_NUM_CLASSES, MODEL_INPUT_SCALE,
     MODEL_INPUT_ZERO_POINT); an RGB model is refused unless this firmware tree reads MODEL_CHANNELS (app_core.cc),
     MODEL_LABELS order, g_model_len, TFL3 FlatBuffer magic, and byte-for-byte parity with model_int8.tflite.
  3. Prints holdout + production fw_gate_pass telemetry (overall and per-signer when present).
"""
import argparse
import hashlib
import json
import os
import re
import sys
import zipfile
import zlib

EXPECTED_LABELS = (
    list("ABCDEFGHIKLMNOPQRSTUVWXY")
    + [str(i) for i in range(10)]
    + ["XAC_NHAN", "XOA", "KHOANG_TRANG", "NONE"]
)


def read_bundle(src_path):
    """Return dict of filename -> raw bytes from a ketqua_*.zip archive, directory, or single model_data.h file."""
    want = ("model_data.h", "model_int8.tflite", "result.json")
    out = {}
    if os.path.isfile(src_path) and src_path.lower().endswith(".zip"):
        with zipfile.ZipFile(src_path, "r") as zf:
            by_base = {os.path.basename(i.filename): i for i in zf.infolist() if not i.is_dir()}
            for name in want:
                if name in by_base:
                    out[name] = zf.read(by_base[name])
    elif os.path.isfile(src_path) and src_path.lower().endswith(".h"):
        with open(src_path, "rb") as f:
            out["model_data.h"] = f.read()
        parent = os.path.dirname(os.path.abspath(src_path))
        for sib in ("model_int8.tflite", "result.json"):
            fp = os.path.join(parent, sib)
            if os.path.isfile(fp):
                with open(fp, "rb") as f:
                    out[sib] = f.read()
    elif os.path.isdir(src_path):
        for name in want:
            fp = os.path.join(src_path, name)
            if os.path.isfile(fp):
                with open(fp, "rb") as f:
                    out[name] = f.read()
    else:
        raise FileNotFoundError(f"Bundle not found (expected .zip, directory, or .h): {src_path}")
    return out


def parse_model_header(hdr_text):
    m_img = re.search(r"#define\s+MODEL_IMG\s+(\d+)", hdr_text)
    m_ch = re.search(r"#define\s+MODEL_CHANNELS\s+(\d+)", hdr_text)
    m_cls = re.search(r"#define\s+MODEL_NUM_CLASSES\s+(\d+)", hdr_text)
    m_sc = re.search(r"#define\s+MODEL_INPUT_SCALE\s+([0-9eE.+-]+)f?", hdr_text)
    m_zp = re.search(r"#define\s+MODEL_INPUT_ZERO_POINT\s+(-?\d+)", hdr_text)
    m_lbl = re.search(r"MODEL_LABELS\[\]\s*=\s*\{([^}]*)\}", hdr_text, re.S)
    m_arr = re.search(r"g_model\[\]\s*=\s*\{([^}]*)\}", hdr_text, re.S)
    m_len = re.search(r"g_model_len\s*=\s*(\d+)", hdr_text)
    if not all((m_img, m_cls, m_sc, m_zp, m_lbl, m_arr, m_len)):
        raise ValueError("model_data.h is missing required macro or g_model definitions")

    labels = re.findall(r'"([^"]+)"', m_lbl.group(1))
    hex_bytes = re.findall(r"0[xX]([0-9a-fA-F]{1,2})", m_arr.group(1))
    model_bytes = bytes(int(h, 16) for h in hex_bytes)
    declared_len = int(m_len.group(1))
    if len(model_bytes) != declared_len:
        raise ValueError(f"g_model length mismatch: parsed {len(model_bytes)} bytes != g_model_len {declared_len}")

    return {
        "img": int(m_img.group(1)),
        "channels": int(m_ch.group(1)) if m_ch else 1,
        "num_classes": int(m_cls.group(1)),
        "scale": float(m_sc.group(1)),
        "zero_point": int(m_zp.group(1)),
        "labels": labels,
        "bytes": model_bytes,
    }


def firmware_reads_channels(repo_root):
    """True if this firmware tree feeds MODEL_CHANNELS-sized input (RGB support in app_core.cc + image_provider.c)."""
    try:
        with open(os.path.join(repo_root, "app", "src", "app_core.cc"), encoding="utf-8") as f:
            core = f.read()
        with open(os.path.join(repo_root, "app", "src", "image_provider.c"), encoding="utf-8") as f:
            prov = f.read()
    except OSError:
        return False
    return "MODEL_CHANNELS" in core and "image_provider_get_frame" in core and "image_provider_get_frame" in prov


def atomic_write_bytes(dst_path, payload):
    d_dir, b_name = os.path.split(os.path.abspath(dst_path))
    tmp_path = os.path.join(d_dir, f"._tmp_{os.getpid()}_{b_name}")
    try:
        with open(tmp_path, "wb") as f:
            f.write(payload)
        os.replace(tmp_path, dst_path)
    finally:
        if os.path.exists(tmp_path):
            try:
                os.remove(tmp_path)
            except OSError:
                pass


def main():
    repo_root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    default_dst = os.path.join(repo_root, "app", "inc", "model_data.h")

    ap = argparse.ArgumentParser(description="Verify and deploy CE340 TFLite model_data.h")
    ap.add_argument("bundle", help="Path to ketqua_*.zip, directory, or standalone model_data.h")
    ap.add_argument("--dst", default=default_dst, help=f"Destination header (default: {default_dst})")
    ap.add_argument("--apply", action="store_true", help="Atomically copy verified model_data.h into --dst")
    args = ap.parse_args()

    files = read_bundle(args.bundle)
    if "model_data.h" not in files:
        sys.exit("ERROR: model_data.h not found in bundle")

    hdr_raw = files["model_data.h"]
    hdr_text = hdr_raw.decode("utf-8")
    hdr = parse_model_header(hdr_text)

    errors = []
    if hdr["img"] != 96:
        errors.append(f"MODEL_IMG={hdr['img']} (expected 96)")
    if hdr["channels"] not in (1, 3):
        errors.append(f"MODEL_CHANNELS={hdr['channels']} (expected 1 = gray or 3 = RGB)")
    elif hdr["channels"] == 3 and not firmware_reads_channels(repo_root):
        errors.append("RGB model (MODEL_CHANNELS 3) but this firmware tree has no MODEL_CHANNELS support in "
                      "app/src/app_core.cc + image_provider.c: the board would refuse the model at self-test")
    if hdr["num_classes"] != len(EXPECTED_LABELS):
        errors.append(f"MODEL_NUM_CLASSES={hdr['num_classes']} (expected {len(EXPECTED_LABELS)})")
    if hdr["labels"] != EXPECTED_LABELS:
        errors.append("MODEL_LABELS order does not match firmware EXPECTED_LABELS")
    if not (0.95 <= hdr["scale"] <= 1.05):
        errors.append(f"MODEL_INPUT_SCALE={hdr['scale']} out of [0.95, 1.05]")
    if not (-128 <= hdr["zero_point"] <= -120):
        errors.append(f"MODEL_INPUT_ZERO_POINT={hdr['zero_point']} out of [-128, -120]")
    if len(hdr["bytes"]) < 16 or hdr["bytes"][4:8] != b"TFL3":
        errors.append(f"g_model does not have valid TFLite v3 FlatBuffer header (magic={hdr['bytes'][4:8]!r})")

    if "model_int8.tflite" in files:
        tfl_raw = files["model_int8.tflite"]
        if hdr["bytes"] != tfl_raw:
            errors.append(f"Byte mismatch: model_data.h ({len(hdr['bytes'])} B) != model_int8.tflite ({len(tfl_raw)} B)")
    else:
        print("WARN: model_int8.tflite not in bundle; skipping byte-for-byte tflite comparison")

    res = None
    if "result.json" in files:
        res = json.loads(files["result.json"].decode("utf-8"))
        if res.get("class_names") and res["class_names"] != EXPECTED_LABELS:
            errors.append("result.json class_names does not match firmware EXPECTED_LABELS")
        if abs(float(res.get("input_scale", hdr["scale"])) - hdr["scale"]) > 1e-5:
            errors.append("result.json input_scale disagrees with model_data.h")
        if int(res.get("input_zero_point", hdr["zero_point"])) != hdr["zero_point"]:
            errors.append("result.json input_zero_point disagrees with model_data.h")
        if int(res.get("input_channels", hdr["channels"])) != hdr["channels"]:
            errors.append("result.json input_channels disagrees with MODEL_CHANNELS in model_data.h")

    crc32_hex = f"{zlib.crc32(hdr['bytes']) & 0xffffffff:08x}"
    sha12 = hashlib.sha256(hdr["bytes"]).hexdigest()[:12]
    print(f"Bundle     : {args.bundle}")
    print(f"Header     : {hdr['num_classes']} classes, {hdr['img']}x{hdr['img']}x{hdr['channels']} "
          f"({'RGB' if hdr['channels'] == 3 else 'gray'}), scale={hdr['scale']:.8f}, zp={hdr['zero_point']}")
    print(f"Model blob : {len(hdr['bytes'])} bytes ({len(hdr['bytes'])/1024:.1f} KB) | CRC32={crc32_hex} | SHA256={sha12}")
    if "model_int8.tflite" in files and not errors:
        print("Parity     : EXACT byte-for-byte match with model_int8.tflite")

    if res is not None:
        print(f"Pipeline   : {res.get('pipeline_ver', '(legacy)')} | trained_final_on_all_own={res.get('trained_final_on_all_own')}")
        print(f"Holdout    : {res.get('test_person')} (n={res.get('n_test_own')}) -> f32={res.get('acc_float32_own')} | int8={res.get('acc_int8_own')}")
        print(f"Prod fit   : own_int8={res.get('acc_int8_prod_own_fit')} | pub_int8={res.get('acc_int8_prod_public')} | min_cls_rec={res.get('prod_min_class_recall')}")
        if res.get("lowest5_holdout_int8"):
            print("Holdout lowest5 fw_gate:")
            for k, v in res["lowest5_holdout_int8"].items():
                print(f"  {k:12s}: fw_gate={v['fw_gate_pass']:.1%} raw_rec={v['recall']:.1%} med_p={v['median_mode_prob']:.1%} conf={v['top_conf']}")
        if res.get("lowest5_prod_by_signer_int8"):
            for sg, lo5 in sorted(res["lowest5_prod_by_signer_int8"].items()):
                brief = ", ".join(f"{k}:{v['fw_gate_pass']:.0%}" for k, v in lo5.items())
                print(f"Prod [{sg}] lowest5 fw_gate: {brief}")
        elif res.get("lowest5_prod_own_int8"):
            brief = ", ".join(f"{k}:{v['fw_gate_pass']:.0%}" for k, v in res["lowest5_prod_own_int8"].items())
            print(f"Prod lowest5 fw_gate: {brief}")

    if errors:
        print("\nFAILED VERIFICATION:")
        for e in errors:
            print(" -", e)
        sys.exit(1)

    if args.apply:
        atomic_write_bytes(args.dst, hdr_raw)
        print(f"\nDEPLOYED atomically to: {args.dst}")
    else:
        print(f"\nVERIFIED OK (dry-run; pass --apply to write {args.dst})")


if __name__ == "__main__":
    main()
