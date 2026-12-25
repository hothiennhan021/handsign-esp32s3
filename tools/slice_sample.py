"""Cắt file mẫu 'bảng chữ cái tiếng Việt' thành từng chữ.

    python tools/slice_sample.py hn_bang_chu_cai.mp3 raw/vi_sample

File mẫu: nhạc mở đầu, câu "Bảng chữ cái tiếng Việt", rồi 29 chữ cái theo thứ tự
a ă â b c d đ e ê g h i k l m n o ô ơ p q r s t u ư v x y, mỗi chữ cách nhau
khoảng lặng > 1 s. Script tách theo khoảng lặng, bỏ 2 đoạn đầu, gán theo thứ tự
và ghi raw/vi_sample/NNNN.wav theo số track trong tracks.py.
"""
import subprocess, sys, os, wave
import numpy as np
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from tracks import TRACKS

ORDER = ["A", "A_BREVE", "A_CIRC", "B", "C", "D", "D_STROKE", "E", "E_CIRC", "G", "H", "I", "K",
         "L", "M", "N", "O", "O_CIRC", "O_HORN", "P", "Q", "R", "S", "T", "U", "U_HORN", "V", "X", "Y"]
SKIP_HEAD = 2          # nhạc mở đầu + câu tiêu đề
SR = 44100

src, out = sys.argv[1], sys.argv[2]
pcm = subprocess.run(["ffmpeg", "-v", "error", "-i", src, "-ac", "1", "-ar", str(SR), "-f", "s16le", "-"],
                     check=True, capture_output=True).stdout
x = np.frombuffer(pcm, np.int16).astype(np.float32) / 32768

hop = int(0.01 * SR); n = len(x) // hop
db = 20 * np.log10(np.sqrt((x[:n*hop].reshape(n, hop) ** 2).mean(1) + 1e-12) / (np.abs(x).max() + 1e-12))
on = db > -35
segs, i = [], 0
while i < n:
    if not on[i]: i += 1; continue
    j = last = i
    while j < n and (on[j] or (j - last) * 0.01 < 0.25):
        if on[j]: last = j
        j += 1
    if (last - i) * 0.01 > 0.08: segs.append((i, last + 1))
    i = j

letters = segs[SKIP_HEAD:]
if len(letters) != len(ORDER):
    sys.exit(f"tách được {len(letters)} đoạn chữ, cần {len(ORDER)} — kiểm tra ngưỡng/khoảng lặng")

track_of = {key: t for t, key, *_ in TRACKS}
os.makedirs(out, exist_ok=True)
for (a, b), key in zip(letters, ORDER):
    # mở rộng tới khi tín hiệu xuống dưới -55 dB để không cắt mất phụ âm đầu / đuôi thanh
    while a > 0 and db[a - 1] > -55: a -= 1
    while b < n and db[b] > -55: b += 1
    seg = x[max(0, (a - 3) * hop):(b + 5) * hop]
    path = os.path.join(out, f"{track_of[key]:04d}.wav")
    with wave.open(path, "wb") as w:
        w.setnchannels(1); w.setsampwidth(2); w.setframerate(SR)
        w.writeframes(np.clip(seg * 32767, -32768, 32767).astype(np.int16).tobytes())
    print(f"{track_of[key]:04d} {key:9s} {len(seg)/SR:.2f}s")
