"""Sinh bộ clip tiếng Việt bằng Piper vais1000, chọn bản tốt nhất bằng ASR.

Với mỗi mục, tạo nhiều ứng viên (đọc riêng ở nhiều tốc độ, kéo dài nguyên âm,
cắt từ câu mang "tôi đọc X tiếp."). Mỗi ứng viên được ghép lại vào câu
"tôi đọc ... tiếp." rồi cho ASR zipformer-vi nghe; chọn ứng viên mà ASR nghe
đúng từ cần đọc (ưu tiên bản dài, tự nhiên hơn). Ghi report.csv.

python3 build_vi.py <piper.onnx> <asr_dir> <out_dir>
"""
import sys, os, glob, wave, csv
import numpy as np, sherpa_onnx
from piper import PiperVoice, SynthesisConfig
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from tracks import TRACKS
from phon import synth_stretched

model, asr_dir, out_dir = sys.argv[1:4]
V = PiperVoice.load(model); SR = V.config.sample_rate
rec = sherpa_onnx.OfflineRecognizer.from_transducer(
    encoder=glob.glob(f"{asr_dir}/encoder*.onnx")[0], decoder=glob.glob(f"{asr_dir}/decoder*.onnx")[0],
    joiner=glob.glob(f"{asr_dir}/joiner*.onnx")[0], tokens=f"{asr_dir}/tokens.txt", num_threads=4)

def norm(a, peak=0.9):
    a = np.asarray(a, np.float32); m = np.abs(a).max()
    return a * (peak / m) if m > 0 else a

def tts(text, ls=1.15):
    cfg = SynthesisConfig(length_scale=ls, noise_scale=0.4, noise_w_scale=0.5, normalize_audio=False)
    return norm(np.concatenate([c.audio_float_array for c in V.synthesize(text, cfg)]))

HOP = int(0.005 * SR)
def env(a):
    n = len(a) // HOP
    return np.sqrt(np.mean(a[:n*HOP].reshape(n, HOP) ** 2, axis=1) + 1e-10)

def trim(a, thr_db=-38):
    e = env(a); on = np.where(20*np.log10(e/e.max()) > thr_db)[0]
    if len(on) == 0: return a
    return a[max(0, (on[0]-2)*HOP):min(len(a), (on[-1]+4)*HOP)]

def fade(a, ms=8):
    n = int(SR*ms/1000); w = np.linspace(0, 1, n, dtype=np.float32)
    a = a.copy(); a[:n] *= w; a[-n:] *= w[::-1]; return a

def asr(a):
    s = rec.create_stream(); s.accept_waveform(SR, a.astype(np.float32)); rec.decode_stream(s)
    r = s.result; words = []
    for tok, ts in zip(r.tokens, r.timestamps):
        if tok[:1] in (" ", "▁") or not words: words.append([tok.lstrip(" ▁").lower(), ts])
        else: words[-1][0] += tok.lower()
    return r.text.strip().lower(), words

def canon(s):
    return s.lower().replace("xóa", "xoá")

def carrier_cut(text):
    a = tts(f"tôi đọc {text} tiếp.")
    _, w = asr(a)
    if len(w) < 4: return None
    e = env(a)
    def valley(t, lo, hi):
        i0 = max(0, int((t+lo)/0.005)); i1 = min(len(e), int((t+hi)/0.005))
        return (i0 + int(np.argmin(e[i0:i1]))) * 0.005 if i1 > i0 else t
    s = valley(w[2][1], -0.12, 0.03); t = valley(w[-1][1], -0.10, 0.03)
    return norm(a[int(s*SR):int(t*SR)]) if t - s > 0.08 else None

LEAD = tts("tôi đọc"); TAIL = tts("tiếp."); GAP = np.zeros(int(0.06*SR), np.float32)
def recheck(clip, target):
    heard, _ = asr(np.concatenate([LEAD, GAP, clip, GAP, TAIL]))
    words = canon(heard).split()
    return canon(heard), f" {canon(target)} " in f" {' '.join(words)} "

os.makedirs(out_dir, exist_ok=True)
rows = []
for track, key, disp, grp, vi, en in TRACKS:
    cands = []
    for ls in (1.6, 1.3, 1.0):
        cands.append((f"isolated_ls{ls}", tts(vi + ".", ls)))
    for rep in (2, 3):
        cands.append((f"stretch_v{rep}", norm(synth_stretched(V, vi + ".", vowel_rep=rep, ls=1.2))))
    c = carrier_cut(vi)
    if c is not None: cands.append(("carrier", c))
    best = None
    for name, a in cands:
        a = fade(trim(a)); heard, ok = recheck(a, vi)
        if ok and (best is None or len(a) > len(best[1])):
            best = (name, a, heard)
    status = "asr_ok" if best else "CHECK_BY_EAR"
    if best is None:
        best = (cands[0][0], fade(trim(cands[0][1])), "")
    name, a, heard = best
    pcm = np.clip(a*32767, -32768, 32767).astype(np.int16)
    with wave.open(os.path.join(out_dir, f"{track:04d}.wav"), "wb") as w:
        w.setnchannels(1); w.setsampwidth(2); w.setframerate(SR); w.writeframes(pcm.tobytes())
    rows.append([f"{track:04d}", key, vi, name, status, f"{len(a)/SR:.2f}", heard])
    print(f"{track:04d} {key:10s} {vi!r:16s} {status:12s} {name:14s} {len(a)/SR:.2f}s heard={heard!r}")

with open(os.path.join(out_dir, "report.csv"), "w", newline="", encoding="utf-8") as f:
    csv.writer(f).writerows([["track", "key", "text", "method", "status", "dur_s", "asr_recheck"]] + rows)
ok = sum(r[4] == "asr_ok" for r in rows); print(f"ASR xác nhận: {ok}/{len(rows)}")
