"""Sinh WAV thô bằng Piper (offline).
python3 synth.py <model.onnx> <out_dir> <vi|en> [length_scale]
"""
import sys, os, wave
from piper import PiperVoice, SynthesisConfig
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from tracks import TRACKS

model, out_dir, lang = sys.argv[1], sys.argv[2], sys.argv[3]
ls = float(sys.argv[4]) if len(sys.argv) > 4 else 1.0
voice = PiperVoice.load(model)
cfg = SynthesisConfig(length_scale=ls, noise_scale=0.4, noise_w_scale=0.5)
os.makedirs(out_dir, exist_ok=True)
for track, key, disp, grp, vi, en in TRACKS:
    text = vi if lang == "vi" else en
    if text is None:
        continue
    text = text.strip().rstrip(".") + "."
    path = os.path.join(out_dir, f"{track:04d}.wav")
    with wave.open(path, "wb") as w:
        voice.synthesize_wav(text, w, syn_config=cfg)
    with wave.open(path) as w:
        print(f"{track:04d} {key:10s} {text!r:20s} {w.getnframes()/w.getframerate():.2f}s")
