"""Chuẩn hoá audio thô và đóng gói cây thư mục thẻ SD cho DFPlayer Mini.

    python tools/make_sdcard.py --vi raw/vi --en raw/en --out sdcard

Kết quả:
    sdcard/01/001_A.mp3 ... 051_KHONG_NHAN_RA.mp3  tiếng Việt (playFolder(1, n))
    sdcard/02/...  tiếng Anh (playFolder(2, n))
Cùng số track ở hai thư mục = cùng ký tự, firmware đổi ngôn ngữ chỉ bằng số thư mục.
Mục không có bản tiếng Anh (Ă Â Ê..., dấu thanh) dùng lại bản tiếng Việt.
Cũng sinh components/audio_tracks/include/audio_tracks.h và tools/tracks.csv.

Cần ffmpeg trong PATH.
"""
import argparse, csv, glob, os, subprocess, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from tracks import TRACKS, file_name

# 120 ms lặng đầu: nhiều module DFPlayer (nhất là bản clone) nuốt ~100 ms đầu file.
AF = ("silenceremove=start_periods=1:start_threshold=-45dB,areverse,"
      "silenceremove=start_periods=1:start_threshold=-45dB,areverse,"
      "loudnorm=I=-16:TP=-1.5:LRA=11,adelay=120,apad=pad_dur=0.15")

def find(src, track):
    hits = glob.glob(os.path.join(src, f"{track:04d}.*"))
    return hits[0] if hits else None

def convert(src, dst):
    subprocess.run(["ffmpeg", "-y", "-loglevel", "fatal", "-i", src, "-af", AF,
                    "-ac", "1", "-ar", "44100", "-c:a", "libmp3lame", "-b:a", "128k",
                    "-map_metadata", "-1", "-id3v2_version", "0", dst], check=True)

def write_header(path):
    lines = ["// Tự sinh bởi tools/make_sdcard.py — KHÔNG sửa tay, sửa tools/tracks.py rồi chạy lại.",
             "#pragma once", "", "#ifdef __cplusplus", 'extern "C" {', "#endif", "",
             "/* Thư mục trên thẻ SD */",
             "#define AUDIO_FOLDER_VI 1   /* SD:/01/NNN.mp3 */",
             "#define AUDIO_FOLDER_EN 2   /* SD:/02/NNN.mp3 */", "",
             "/* Số track (dùng chung cho cả hai thư mục) */",
             "typedef enum {", "    AUDIO_NONE = 0,"]
    for track, key, disp, grp, vi, en in TRACKS:
        lines.append(f"    AUDIO_{key:<10s} = {track},  /* {grp:9s} '{disp}' : {vi} */")
    lines += [f"    AUDIO_TRACK_COUNT = {len(TRACKS)}", "} audio_track_t;", "",
              "/* Ký tự ASCII nhận diện được -> track. Trả AUDIO_NONE nếu không có. */",
              "static inline audio_track_t audio_track_from_char(char c)", "{",
              "    if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');",
              "    switch (c) {"]
    for track, key, disp, grp, vi, en in TRACKS:
        if grp in ("letter", "digit"):
            lines.append(f"    case '{disp}': return AUDIO_{key};")
    lines += ["    case ' ': return AUDIO_SPACE;", "    default:  return AUDIO_NONE;", "    }", "}", "",
              "#ifdef __cplusplus", "}", "#endif", ""]
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(lines))

ap = argparse.ArgumentParser()
ap.add_argument("--vi", required=True, nargs="+",
                help="một hoặc nhiều thư mục, theo thứ tự ưu tiên; thư mục sau chỉ dùng để lấp chỗ thiếu")
ap.add_argument("--en", default=None)
ap.add_argument("--fill-tag", default="TAM",
                help="hậu tố gắn vào tên file lấy từ thư mục lấp chỗ (để dễ nhận ra file cần thay)")
ap.add_argument("--out", default="sdcard")
HERE = os.path.dirname(os.path.abspath(__file__))
ap.add_argument("--header", default=os.path.join(HERE, "..", "components", "audio_tracks",
                "include", "audio_tracks.h"))
ap.add_argument("--csv", default=os.path.join(HERE, "tracks.csv"))
a = ap.parse_args()

for folder in ("01", "02"):
    os.makedirs(os.path.join(a.out, folder), exist_ok=True)
rows = []
for track, key, disp, grp, vi, en in TRACKS:
    src_vi, rank = None, None
    for r, d in enumerate(a.vi):
        src_vi = find(d, track)
        if src_vi: rank = r; break
    if not src_vi:
        sys.exit(f"thiếu file tiếng Việt cho track {track:04d} ({key})")
    name = file_name(track, key)
    name_vi = name if rank == 0 else name.replace(".mp3", f"_{a.fill_tag}.mp3")
    convert(src_vi, os.path.join(a.out, "01", name_vi))
    src_en = find(a.en, track) if a.en and en else None
    convert(src_en or src_vi, os.path.join(a.out, "02", name))
    rows.append([track, key, disp, grp, vi, en or f"(dùng bản vi) {vi}",
                 f"/01/{name_vi}", f"/02/{name}", os.path.basename(os.path.normpath(a.vi[rank]))])
    print(f"{name_vi:28s} <- {src_vi}")

with open(a.csv, "w", newline="", encoding="utf-8-sig") as f:
    csv.writer(f).writerows([["track", "key", "char", "group", "text_vi", "text_en", "file_vi", "file_en", "nguon_vi"]] + rows)
write_header(os.path.abspath(a.header))
print("xong:", os.path.abspath(a.out))
