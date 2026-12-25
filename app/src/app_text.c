/* Text assembly and Vietnamese Telex input.
 *
 * The word being typed is stored as raw keys (e.g. "CHAOF") and re-rendered from scratch with
 * the Telex rules every time it is displayed (e.g. "CHÀO"), so DELETE only has to drop the last key.
 *   AA EE OO -> Â Ê Ô     AW OW UW -> Ă Ơ Ư (UOW -> ƯƠ)     DD -> Đ
 *   S F R X 5 -> acute, grave, hook, tilde, dot-below (the digit 5 replaces J, which is a motion sign)
 *   Pressing the same tone key again removes the tone and keeps the letter (e.g. "ASS" -> "AS").
 * Tone placement follows the traditional style: a vowel with a circumflex/breve/horn first;
 * otherwise, with 3 vowels the middle one; with 2 vowels the second one if a final consonant
 * follows, else the first one (HÒA, MÙA, TOÁN).
 */
#include "app_text.h"
#include <string.h>

#define MAX_TEXT 384      // bytes of committed UTF-8 text
#define MAX_KEYS 24       // max keys per word

enum { MOD_NONE = 0, MOD_CIRC, MOD_BREVE, MOD_HORN, MOD_STROKE };

typedef struct { char base; unsigned char mod; } unit_t;

static char s_text[MAX_TEXT];
static char s_keys[MAX_KEYS + 1];
static int s_nkeys = 0;
static text_mode_t s_mode = TEXT_MODE_VI_TELEX;

/* rows: A Ă Â E Ê I O Ô Ơ U Ư Y; columns: no tone, acute, grave, hook, tilde, dot-below */
static const char *const VOWEL[12][6] = {
  {"A", "Á", "À", "Ả", "Ã", "Ạ"}, {"Ă", "Ắ", "Ằ", "Ẳ", "Ẵ", "Ặ"}, {"Â", "Ấ", "Ầ", "Ẩ", "Ẫ", "Ậ"},
  {"E", "É", "È", "Ẻ", "Ẽ", "Ẹ"}, {"Ê", "Ế", "Ề", "Ể", "Ễ", "Ệ"}, {"I", "Í", "Ì", "Ỉ", "Ĩ", "Ị"},
  {"O", "Ó", "Ò", "Ỏ", "Õ", "Ọ"}, {"Ô", "Ố", "Ồ", "Ổ", "Ỗ", "Ộ"}, {"Ơ", "Ớ", "Ờ", "Ở", "Ỡ", "Ợ"},
  {"U", "Ú", "Ù", "Ủ", "Ũ", "Ụ"}, {"Ư", "Ứ", "Ừ", "Ử", "Ữ", "Ự"}, {"Y", "Ý", "Ỳ", "Ỷ", "Ỹ", "Ỵ"},
};

static int is_vowel(char c) { return c == 'A' || c == 'E' || c == 'I' || c == 'O' || c == 'U' || c == 'Y'; }

static int tone_of(char k) {
  switch (k) { case 'S': return 1; case 'F': return 2; case 'R': return 3; case 'X': return 4; case '5': case 'J': return 5; }
  return 0;
}

static int vowel_row(unit_t u) {
  switch (u.base) {
    case 'A': return u.mod == MOD_BREVE ? 1 : (u.mod == MOD_CIRC ? 2 : 0);
    case 'E': return u.mod == MOD_CIRC ? 4 : 3;
    case 'I': return 5;
    case 'O': return u.mod == MOD_CIRC ? 7 : (u.mod == MOD_HORN ? 8 : 6);
    case 'U': return u.mod == MOD_HORN ? 10 : 9;
    case 'Y': return 11;
  }
  return -1;
}

/* Vowel positions in the word (skips U after Q, and I after G when a vowel follows) */
static int vowel_idx(const unit_t *u, int n, int *idx) {
  int m = 0;
  for (int i = 0; i < n; i++) {
    if (!is_vowel(u[i].base)) continue;
    if (i > 0 && u[i].base == 'U' && u[i - 1].base == 'Q') continue;
    if (i > 0 && u[i].base == 'I' && u[i - 1].base == 'G' && i + 1 < n && is_vowel(u[i + 1].base)) continue;
    idx[m++] = i;
  }
  return m;
}

static int has_vowel(const unit_t *u, int n) { int idx[MAX_KEYS]; return vowel_idx(u, n, idx) > 0; }

/* Builds a Telex word from the raw keys; returns the unit count and stores the tone in *tone */
static int build(const char *keys, int nk, unit_t *u, int *tone) {
  int n = 0;
  *tone = 0;
  for (int i = 0; i < nk; i++) {
    char k = keys[i];
    int t = tone_of(k);
    if (t && has_vowel(u, n)) {
      if (t == *tone) {                     // same tone key again: drop the tone, keep the letter
        *tone = 0;
        if (k != '5' && n < MAX_KEYS) { u[n].base = k; u[n].mod = MOD_NONE; n++; }
      } else {
        *tone = t;
      }
      continue;
    }
    if (k == '5') continue;                  // 5 only means dot-below
    if (k == 'W') {
      int idx[MAX_KEYS], m = vowel_idx(u, n, idx), done = 0;
      for (int j = m - 1; j > 0 && !done; j--)            // UO -> ƯƠ
        if (u[idx[j - 1]].base == 'U' && u[idx[j]].base == 'O' && idx[j] == idx[j - 1] + 1 &&
            u[idx[j - 1]].mod == MOD_NONE && u[idx[j]].mod == MOD_NONE) {
          u[idx[j - 1]].mod = MOD_HORN; u[idx[j]].mod = MOD_HORN; done = 1;
        }
      for (int j = m - 1; j >= 0 && !done; j--) {
        unit_t *v = &u[idx[j]];
        if (v->mod != MOD_NONE) { done = 2; break; }       // already has a circumflex/horn: ignore the extra W
        if (v->base == 'A') { v->mod = MOD_BREVE; done = 1; }
        else if (v->base == 'O' || v->base == 'U') { v->mod = MOD_HORN; done = 1; }
      }
      if (!done && n < MAX_KEYS) { u[n].base = 'U'; u[n].mod = MOD_HORN; n++; }   // standalone W -> Ư
      continue;
    }
    if ((k == 'A' || k == 'E' || k == 'O') && n > 0 && u[n - 1].base == k && u[n - 1].mod == MOD_NONE) {
      u[n - 1].mod = MOD_CIRC; continue;
    }
    if (k == 'D' && n > 0 && u[n - 1].base == 'D' && u[n - 1].mod == MOD_NONE) {
      u[n - 1].mod = MOD_STROKE; continue;
    }
    if (n < MAX_KEYS) { u[n].base = k; u[n].mod = MOD_NONE; n++; }
  }
  return n;
}

static int tone_pos(const unit_t *u, int n) {
  int idx[MAX_KEYS], m = vowel_idx(u, n, idx);
  if (m == 0) return -1;
  int pos = -1;
  for (int j = 0; j < m; j++)
    if (u[idx[j]].mod == MOD_CIRC || u[idx[j]].mod == MOD_BREVE || u[idx[j]].mod == MOD_HORN) pos = idx[j];
  if (pos >= 0) return pos;
  if (m == 1) return idx[0];
  if (m >= 3) return idx[1];
  return (idx[1] + 1 < n) ? idx[1] : idx[0];   // final consonant present -> second vowel
}

static void append(char *out, size_t n, const char *s) {
  size_t a = strlen(out), b = strlen(s);
  if (a + b + 1 > n) return;
  memcpy(out + a, s, b + 1);
}

static void render_word(char *out, size_t n) {
  out[0] = 0;
  if (s_mode != TEXT_MODE_VI_TELEX) {         // other modes: keep the keys as typed
    for (int i = 0; i < s_nkeys; i++) { char c[2] = {s_keys[i], 0}; append(out, n, c); }
    return;
  }
  unit_t u[MAX_KEYS];
  int tone, nu = build(s_keys, s_nkeys, u, &tone);
  int tp = tone ? tone_pos(u, nu) : -1;
  for (int i = 0; i < nu; i++) {
    int row = vowel_row(u[i]);
    if (row >= 0) append(out, n, VOWEL[row][i == tp ? tone : 0]);
    else if (u[i].base == 'D' && u[i].mod == MOD_STROKE) append(out, n, "Đ");
    else { char c[2] = {u[i].base, 0}; append(out, n, c); }
  }
}

static void commit_word(void) {
  char w[MAX_KEYS * 4 + 1];
  render_word(w, sizeof(w));
  size_t need = strlen(w);
  while (strlen(s_text) + need + 2 > MAX_TEXT) {   // buffer full: drop the oldest word
    char *sp = strchr(s_text, ' ');
    if (!sp) { s_text[0] = 0; break; }
    memmove(s_text, sp + 1, strlen(sp + 1) + 1);
  }
  append(s_text, MAX_TEXT, w);
  s_nkeys = 0; s_keys[0] = 0;
}

void text_reset(void) { s_text[0] = 0; s_nkeys = 0; s_keys[0] = 0; }

void text_set_mode(text_mode_t m) {
  if (s_nkeys) { commit_word(); append(s_text, MAX_TEXT, " "); }
  s_mode = m;
}

text_mode_t text_get_mode(void) { return s_mode; }

const char *text_mode_name(text_mode_t m) {
  switch (m) {
    case TEXT_MODE_NUM: return "Số";
    case TEXT_MODE_VI_TELEX: return "Tiếng Việt (Telex)";
    case TEXT_MODE_VI: return "Tiếng Việt";
    case TEXT_MODE_EN: return "Tiếng Anh";
    default: return "?";
  }
}

static text_fx_t mark_fx(unit_t u) {
  switch (u.mod) {
    case MOD_BREVE: return TEXT_FX_A_BREVE;
    case MOD_CIRC: return u.base == 'A' ? TEXT_FX_A_CIRC : (u.base == 'E' ? TEXT_FX_E_CIRC : TEXT_FX_O_CIRC);
    case MOD_HORN: return u.base == 'O' ? TEXT_FX_O_HORN : TEXT_FX_U_HORN;
    case MOD_STROKE: return TEXT_FX_D_STROKE;
  }
  return TEXT_FX_KEY;
}

text_fx_t text_key(char k) {
  if (s_mode == TEXT_MODE_VI_TELEX && k == '5') {
    if (s_nkeys >= MAX_KEYS) return TEXT_FX_IGNORED;  // at capacity: do not commit/split word for '5'
    unit_t u0[MAX_KEYS];
    int t0, n0 = build(s_keys, s_nkeys, u0, &t0);
    if (!has_vowel(u0, n0)) return TEXT_FX_IGNORED;  // no vowel yet: reject before MAX_KEYS rollover
  }
  if (s_nkeys >= MAX_KEYS) { commit_word(); }
  s_keys[s_nkeys++] = k; s_keys[s_nkeys] = 0;
  if (s_mode != TEXT_MODE_VI_TELEX) return TEXT_FX_KEY;

  // Compare the word without and with the new key to find what the key did
  unit_t u0[MAX_KEYS], u1[MAX_KEYS];
  int t0, t1;
  int n0 = build(s_keys, s_nkeys - 1, u0, &t0);
  int n1 = build(s_keys, s_nkeys, u1, &t1);
  if (t1 != t0 && t1 != 0) return (text_fx_t)(TEXT_FX_TONE_SAC + t1 - 1);
  for (int i = 0; i < n0 && i < n1; i++)
    if (u1[i].mod != u0[i].mod && u1[i].mod != MOD_NONE) return mark_fx(u1[i]);   // AA -> Â, UW -> Ư, DD -> Đ
  if (n1 > n0 && u1[n1 - 1].mod != MOD_NONE) return mark_fx(u1[n1 - 1]);         // standalone W -> Ư
  if (k == '5') {
    if (t0 == 5 && t1 == 0) return TEXT_FX_TONE_CLEARED;  // second '5' removed the dot-below tone
    s_keys[--s_nkeys] = 0;                                // no vowel yet: drop ghost '5' so DELETE works cleanly
    return TEXT_FX_IGNORED;
  }
  return TEXT_FX_KEY;
}

void text_space(void) {
  if (s_nkeys) commit_word();
  size_t l = strlen(s_text);
  if (l && s_text[l - 1] != ' ') append(s_text, MAX_TEXT, " ");
}

void text_confirm(char *word_out, size_t n) {
  if (word_out && n) render_word(word_out, n);
  text_space();
}

void text_delete(void) {
  if (s_nkeys) { s_keys[--s_nkeys] = 0; return; }
  size_t l = strlen(s_text);
  if (!l) return;
  l--;                                               // step back to the start of the last UTF-8 character
  while (l > 0 && ((unsigned char)s_text[l] & 0xC0) == 0x80) l--;
  s_text[l] = 0;
}

const char *text_committed(void) { return s_text; }

void text_current_word(char *out, size_t n) { render_word(out, n); }
