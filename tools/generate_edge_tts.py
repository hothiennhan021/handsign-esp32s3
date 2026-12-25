"""Sinh bộ giọng chất lượng cao bằng Edge-TTS (chạy trên máy có Internet, ví dụ Windows của nhóm).

    pip install edge-tts
    python tools/generate_edge_tts.py            # tiếng Việt  -> raw/vi/*.mp3
    python tools/generate_edge_tts.py --lang en  # tiếng Anh   -> raw/en/*.mp3

Sau đó chạy tools/make_sdcard.py để chuẩn hoá và đóng gói thẻ SD.
Giọng mặc định: vi-VN-HoaiMyNeural (nữ) / en-US-JennyNeural. Đổi bằng --voice.
"""
import argparse, asyncio, os, sys
import edge_tts
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from tracks import TRACKS

ap = argparse.ArgumentParser()
ap.add_argument("--lang", choices=["vi", "en"], default="vi")
ap.add_argument("--voice", default=None)
ap.add_argument("--rate", default="-15%", help="đọc chậm hơn một chút cho rõ chữ")
ap.add_argument("--out", default=None)
args = ap.parse_args()
voice = args.voice or ("vi-VN-HoaiMyNeural" if args.lang == "vi" else "en-US-JennyNeural")
out = args.out or os.path.join("raw", args.lang)
os.makedirs(out, exist_ok=True)

async def main():
    for track, key, disp, grp, vi, en in TRACKS:
        text = vi if args.lang == "vi" else en
        if text is None:
            continue
        path = os.path.join(out, f"{track:04d}.mp3")
        await edge_tts.Communicate(text + ".", voice, rate=args.rate).save(path)
        print(f"{track:04d} {key:10s} {text}")

asyncio.run(main())
