// Tự sinh bởi tools/make_sdcard.py — KHÔNG sửa tay, sửa tools/tracks.py rồi chạy lại.
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/* Thư mục trên thẻ SD */
#define AUDIO_FOLDER_VI 1   /* SD:/01/NNN.mp3 */
#define AUDIO_FOLDER_EN 2   /* SD:/02/NNN.mp3 */

/* Số track (dùng chung cho cả hai thư mục) */
typedef enum {
    AUDIO_NONE = 0,
    AUDIO_A          = 1,  /* letter    'A' : a */
    AUDIO_B          = 2,  /* letter    'B' : bê */
    AUDIO_C          = 3,  /* letter    'C' : xê */
    AUDIO_D          = 4,  /* letter    'D' : dê */
    AUDIO_E          = 5,  /* letter    'E' : e */
    AUDIO_F          = 6,  /* letter    'F' : ép */
    AUDIO_G          = 7,  /* letter    'G' : giê */
    AUDIO_H          = 8,  /* letter    'H' : hát */
    AUDIO_I          = 9,  /* letter    'I' : i */
    AUDIO_K          = 10,  /* letter    'K' : ca */
    AUDIO_L          = 11,  /* letter    'L' : e lờ */
    AUDIO_M          = 12,  /* letter    'M' : em mờ */
    AUDIO_N          = 13,  /* letter    'N' : en nờ */
    AUDIO_O          = 14,  /* letter    'O' : o */
    AUDIO_P          = 15,  /* letter    'P' : pê */
    AUDIO_Q          = 16,  /* letter    'Q' : quy */
    AUDIO_R          = 17,  /* letter    'R' : e rờ */
    AUDIO_S          = 18,  /* letter    'S' : ét xì */
    AUDIO_T          = 19,  /* letter    'T' : tê */
    AUDIO_U          = 20,  /* letter    'U' : u */
    AUDIO_V          = 21,  /* letter    'V' : vê */
    AUDIO_W          = 22,  /* letter    'W' : vê kép */
    AUDIO_X          = 23,  /* letter    'X' : ích xì */
    AUDIO_Y          = 24,  /* letter    'Y' : i dài */
    AUDIO_D0         = 25,  /* digit     '0' : không */
    AUDIO_D1         = 26,  /* digit     '1' : một */
    AUDIO_D2         = 27,  /* digit     '2' : hai */
    AUDIO_D3         = 28,  /* digit     '3' : ba */
    AUDIO_D4         = 29,  /* digit     '4' : bốn */
    AUDIO_D5         = 30,  /* digit     '5' : năm */
    AUDIO_D6         = 31,  /* digit     '6' : sáu */
    AUDIO_D7         = 32,  /* digit     '7' : bảy */
    AUDIO_D8         = 33,  /* digit     '8' : tám */
    AUDIO_D9         = 34,  /* digit     '9' : chín */
    AUDIO_CONFIRM    = 35,  /* control   'OK' : xác nhận */
    AUDIO_DELETE     = 36,  /* control   'DEL' : xoá */
    AUDIO_SPACE      = 37,  /* control   'SPACE' : khoảng trắng */
    AUDIO_A_BREVE    = 38,  /* vn_letter 'Ă' : á */
    AUDIO_A_CIRC     = 39,  /* vn_letter 'Â' : ớ */
    AUDIO_E_CIRC     = 40,  /* vn_letter 'Ê' : ê */
    AUDIO_O_CIRC     = 41,  /* vn_letter 'Ô' : ô */
    AUDIO_O_HORN     = 42,  /* vn_letter 'Ơ' : ơ */
    AUDIO_U_HORN     = 43,  /* vn_letter 'Ư' : ư */
    AUDIO_D_STROKE   = 44,  /* vn_letter 'Đ' : đê */
    AUDIO_TONE_SAC   = 45,  /* tone      '´' : dấu sắc */
    AUDIO_TONE_HUYEN = 46,  /* tone      '`' : dấu huyền */
    AUDIO_TONE_HOI   = 47,  /* tone      '?' : dấu hỏi */
    AUDIO_TONE_NGA   = 48,  /* tone      '~' : dấu ngã */
    AUDIO_TONE_NANG  = 49,  /* tone      '.' : dấu nặng */
    AUDIO_SYS_READY  = 50,  /* system    '' : sẵn sàng */
    AUDIO_SYS_ERROR  = 51,  /* system    '' : không nhận ra */
    AUDIO_TRACK_COUNT = 51
} audio_track_t;

/* Ký tự ASCII nhận diện được -> track. Trả AUDIO_NONE nếu không có. */
static inline audio_track_t audio_track_from_char(char c)
{
    if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
    switch (c) {
    case 'A': return AUDIO_A;
    case 'B': return AUDIO_B;
    case 'C': return AUDIO_C;
    case 'D': return AUDIO_D;
    case 'E': return AUDIO_E;
    case 'F': return AUDIO_F;
    case 'G': return AUDIO_G;
    case 'H': return AUDIO_H;
    case 'I': return AUDIO_I;
    case 'K': return AUDIO_K;
    case 'L': return AUDIO_L;
    case 'M': return AUDIO_M;
    case 'N': return AUDIO_N;
    case 'O': return AUDIO_O;
    case 'P': return AUDIO_P;
    case 'Q': return AUDIO_Q;
    case 'R': return AUDIO_R;
    case 'S': return AUDIO_S;
    case 'T': return AUDIO_T;
    case 'U': return AUDIO_U;
    case 'V': return AUDIO_V;
    case 'W': return AUDIO_W;
    case 'X': return AUDIO_X;
    case 'Y': return AUDIO_Y;
    case '0': return AUDIO_D0;
    case '1': return AUDIO_D1;
    case '2': return AUDIO_D2;
    case '3': return AUDIO_D3;
    case '4': return AUDIO_D4;
    case '5': return AUDIO_D5;
    case '6': return AUDIO_D6;
    case '7': return AUDIO_D7;
    case '8': return AUDIO_D8;
    case '9': return AUDIO_D9;
    case ' ': return AUDIO_SPACE;
    default:  return AUDIO_NONE;
    }
}

#ifdef __cplusplus
}
#endif
