# Bảng track cho DFPlayer Mini — nguồn chân lý duy nhất cho thẻ SD và firmware.
# (track, key_C, ký tự hiển thị, nhóm, văn bản đọc tiếng Việt, văn bản đọc tiếng Anh)
TRACKS = [
    # --- 24 chữ cái ASL tĩnh (bỏ J, Z) — thứ tự khớp nhãn mô hình ---
    (1,  "A", "A", "letter", "a",       "ay"),
    (2,  "B", "B", "letter", "bê",      "bee"),
    (3,  "C", "C", "letter", "xê",      "see"),
    (4,  "D", "D", "letter", "dê",      "dee"),
    (5,  "E", "E", "letter", "e",       "ee"),
    (6,  "F", "F", "letter", "ép",      "ef"),
    (7,  "G", "G", "letter", "giê",     "jee"),
    (8,  "H", "H", "letter", "hát",     "aitch"),
    (9,  "I", "I", "letter", "i",       "eye"),
    (10, "K", "K", "letter", "ca",      "kay"),
    (11, "L", "L", "letter", "e lờ",    "el"),
    (12, "M", "M", "letter", "em mờ",   "em"),
    (13, "N", "N", "letter", "en nờ",   "en"),
    (14, "O", "O", "letter", "o",       "oh"),
    (15, "P", "P", "letter", "pê",      "pee"),
    (16, "Q", "Q", "letter", "quy",     "cue"),
    (17, "R", "R", "letter", "e rờ",    "are"),
    (18, "S", "S", "letter", "ét xì",   "ess"),
    (19, "T", "T", "letter", "tê",      "tee"),
    (20, "U", "U", "letter", "u",       "you"),
    (21, "V", "V", "letter", "vê",      "vee"),
    (22, "W", "W", "letter", "vê kép",  "double you"),
    (23, "X", "X", "letter", "ích xì",  "ex"),
    (24, "Y", "Y", "letter", "i dài",   "why"),
    # --- 10 chữ số ---
    (25, "D0", "0", "digit", "không",   "zero"),
    (26, "D1", "1", "digit", "một",     "one"),
    (27, "D2", "2", "digit", "hai",     "two"),
    (28, "D3", "3", "digit", "ba",      "three"),
    (29, "D4", "4", "digit", "bốn",     "four"),
    (30, "D5", "5", "digit", "năm",     "five"),
    (31, "D6", "6", "digit", "sáu",     "six"),
    (32, "D7", "7", "digit", "bảy",     "seven"),
    (33, "D8", "8", "digit", "tám",     "eight"),
    (34, "D9", "9", "digit", "chín",    "nine"),
    # --- 3 ký hiệu điều khiển ---
    (35, "CONFIRM", "OK",    "control", "xác nhận",     "confirm"),
    (36, "DELETE",  "DEL",   "control", "xoá",          "delete"),
    (37, "SPACE",   "SPACE", "control", "khoảng trắng", "space"),
    # --- 7 chữ cái tiếng Việt (sau khi ghép Telex) ---
    (38, "A_BREVE", "Ă", "vn_letter", "á",  None),
    (39, "A_CIRC",  "Â", "vn_letter", "ớ",  None),
    (40, "E_CIRC",  "Ê", "vn_letter", "ê",  None),
    (41, "O_CIRC",  "Ô", "vn_letter", "ô",  None),
    (42, "O_HORN",  "Ơ", "vn_letter", "ơ",  None),
    (43, "U_HORN",  "Ư", "vn_letter", "ư",  None),
    (44, "D_STROKE","Đ", "vn_letter", "đê", None),
    # --- 5 dấu thanh ---
    (45, "TONE_SAC",   "´", "tone", "dấu sắc",   None),
    (46, "TONE_HUYEN", "`", "tone", "dấu huyền", None),
    (47, "TONE_HOI",   "?", "tone", "dấu hỏi",   None),
    (48, "TONE_NGA",   "~", "tone", "dấu ngã",   None),
    (49, "TONE_NANG",  ".", "tone", "dấu nặng",  None),
    # --- âm hệ thống ---
    (50, "SYS_READY", "", "system", "sẵn sàng",     "ready"),
    (51, "SYS_ERROR", "", "system", "không nhận ra", "not recognized"),
]

# Tên file dễ đọc trên thẻ SD: NNN_<TÊN>.mp3. DFPlayer chỉ dựa vào 3 chữ số đầu,
# phần sau dấu _ chỉ để người kiểm tra. Chỉ dùng ASCII (chữ Việt ghi theo Telex).
NAMES = {
    "D0": "0", "D1": "1", "D2": "2", "D3": "3", "D4": "4",
    "D5": "5", "D6": "6", "D7": "7", "D8": "8", "D9": "9",
    "CONFIRM": "XAC_NHAN", "DELETE": "XOA", "SPACE": "KHOANG_TRANG",
    "A_BREVE": "AW", "A_CIRC": "AA", "E_CIRC": "EE", "O_CIRC": "OO",
    "O_HORN": "OW", "U_HORN": "UW", "D_STROKE": "DD",
    "TONE_SAC": "DAU_SAC", "TONE_HUYEN": "DAU_HUYEN", "TONE_HOI": "DAU_HOI",
    "TONE_NGA": "DAU_NGA", "TONE_NANG": "DAU_NANG",
    "SYS_READY": "SAN_SANG", "SYS_ERROR": "KHONG_NHAN_RA",
}

def file_name(track, key):
    return f"{track:03d}_{NAMES.get(key, key)}.mp3"
