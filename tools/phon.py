"""Tổng hợp mức âm vị: kéo dài nguyên âm + thêm đuôi lặng để Piper không nuốt âm tiết đơn."""
import numpy as np
from piper import SynthesisConfig

VOWELS = set("aeiouyɛɔəɨɯɤɐæɑɒʌʊɪ") | {"ː"}

def synth_stretched(voice, text, vowel_rep=2, tail=2, ls=1.15):
    cfg = SynthesisConfig(length_scale=ls, noise_scale=0.4, noise_w_scale=0.5)
    out = []
    for sent in voice.phonemize(text):
        ph = []
        for p in sent:
            ph.extend([p] * (vowel_rep if p in VOWELS else 1))
        # đuôi: thêm dấu câu + khoảng trắng để phần kết thúc rơi vào vùng đệm, không rơi vào âm tiết
        if ph and ph[-1] in ".!?,":
            ph = ph[:-1]
        ph += [",", " "] * tail + ["."]
        ids = voice.phonemes_to_ids(ph)
        a = voice.phoneme_ids_to_audio(ids, cfg)
        if isinstance(a, tuple): a = a[0]
        out.append(np.asarray(a, dtype=np.float32))
    return np.concatenate(out)
