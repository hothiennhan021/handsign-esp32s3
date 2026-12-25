/* Host unit tests for Vietnamese Telex text assembly (app/src/app_text.c). */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "app_text.h"

static void type_keys(const char *keys) {
  for (const char *p = keys; *p; p++) (void)text_key(*p);
}

static void assert_word(const char *expected) {
  char w[128];
  text_current_word(w, sizeof w);
  assert(strcmp(w, expected) == 0);
}

static void test_telex_marks_and_tones(void) {
  text_reset();
  text_set_mode(TEXT_MODE_VI_TELEX);

  assert(text_key('C') == TEXT_FX_KEY);
  assert(text_key('H') == TEXT_FX_KEY);
  assert(text_key('A') == TEXT_FX_KEY);
  assert(text_key('O') == TEXT_FX_KEY);
  assert(text_key('F') == TEXT_FX_TONE_HUYEN);
  assert_word("CHÀO");

  /* Traditional tone placement: HOA + F -> HÒA, TOAN + S -> TOÁN, QUA + R -> QUẢ, GIA + F -> GIÀ */
  text_reset();
  type_keys("HOAF");
  assert_word("HÒA");

  text_reset();
  type_keys("TOANS");
  assert_word("TOÁN");

  text_reset();
  type_keys("QUAR");
  assert_word("QUẢ");

  text_reset();
  type_keys("GIAF");
  assert_word("GIÀ");

  /* Compound vowel marks and stroke: DD -> Đ, UOW -> ƯƠ, NGUOWIF -> NGƯỜI */
  text_reset();
  assert(text_key('D') == TEXT_FX_KEY);
  assert(text_key('D') == TEXT_FX_D_STROKE);
  assert(text_key('A') == TEXT_FX_KEY);
  assert(text_key('A') == TEXT_FX_A_CIRC);
  assert(text_key('U') == TEXT_FX_KEY);
  assert(text_key('X') == TEXT_FX_TONE_NGA);
  assert_word("ĐẪU");

  text_reset();
  type_keys("NGUOWIF");
  assert_word("NGƯỜI");

  text_reset();
  assert(text_key('W') == TEXT_FX_U_HORN);
  assert_word("Ư");

  text_reset();
  assert(text_key('A') == TEXT_FX_KEY);
  assert(text_key('W') == TEXT_FX_A_BREVE);
  assert(text_key('N') == TEXT_FX_KEY);
  assert(text_key('5') == TEXT_FX_TONE_NANG);
  assert_word("ẶN");
}

static void test_tone_cancel_and_five_edge_cases(void) {
  text_reset();
  text_set_mode(TEXT_MODE_VI_TELEX);

  /* Pressing '5' with no vowel must be ignored cleanly without ghost keys */
  assert(text_key('5') == TEXT_FX_IGNORED);
  assert_word("");
  assert(text_key('B') == TEXT_FX_KEY);
  assert(text_key('5') == TEXT_FX_IGNORED);
  assert_word("B");
  text_delete();
  assert_word("");

  /* Repeating S removes acute tone and appends literal 'S' */
  text_reset();
  type_keys("ASS");
  assert_word("AS");

  /* Repeating '5' removes dot-below tone and does NOT append literal '5' */
  text_reset();
  assert(text_key('A') == TEXT_FX_KEY);
  assert(text_key('5') == TEXT_FX_TONE_NANG);
  assert_word("Ạ");
  assert(text_key('5') == TEXT_FX_TONE_CLEARED);
  assert_word("A");

  /* At MAX_KEYS (24), '5' must return TEXT_FX_IGNORED without splitting/committing */
  text_reset();
  for (int i = 0; i < 24; i++) assert(text_key('A') != TEXT_FX_IGNORED);
  assert(strcmp(text_committed(), "") == 0);
  assert(text_key('5') == TEXT_FX_IGNORED);
  assert(strcmp(text_committed(), "") == 0);
}

static void test_delete_utf8_and_modes(void) {
  text_reset();
  text_set_mode(TEXT_MODE_VI_TELEX);

  char confirmed[64];
  type_keys("DDAN5");
  text_confirm(confirmed, sizeof confirmed);
  assert(strcmp(confirmed, "ĐẶN") != 0); /* DDAN5 = ĐẠN (no W) */
  assert(strcmp(confirmed, "ĐẠN") == 0);
  assert(strcmp(text_committed(), "ĐẠN ") == 0);

  /* Delete space, then 'N', then multibyte 'Ạ', then multibyte 'Đ' */
  text_delete();
  assert(strcmp(text_committed(), "ĐẠN") == 0);
  text_delete();
  assert(strcmp(text_committed(), "ĐẠ") == 0);
  text_delete();
  assert(strcmp(text_committed(), "Đ") == 0);
  text_delete();
  assert(strcmp(text_committed(), "") == 0);

  /* Switching modes commits pending word + space; non-Telex modes preserve raw keys */
  type_keys("CHAOF");
  text_set_mode(TEXT_MODE_NUM);
  assert(strcmp(text_committed(), "CHÀO ") == 0);
  assert(text_key('5') == TEXT_FX_KEY);
  assert(text_key('0') == TEXT_FX_KEY);
  assert_word("50");

  text_set_mode(TEXT_MODE_EN);
  assert(strcmp(text_committed(), "CHÀO 50 ") == 0);
  assert(text_key('W') == TEXT_FX_KEY);
  assert(text_key('A') == TEXT_FX_KEY);
  assert(text_key('A') == TEXT_FX_KEY);
  assert_word("WAA");
}

static void test_committed_buffer_rollover(void) {
  text_reset();
  text_set_mode(TEXT_MODE_EN);
  for (int w = 0; w < 60; w++) {
    type_keys("ABCDEFGH");
    text_space();
  }
  assert(strlen(text_committed()) < 384);
  assert(strstr(text_committed(), "ABCDEFGH") != NULL);
}

int main(void) {
  test_telex_marks_and_tones();
  test_tone_cancel_and_five_edge_cases();
  test_delete_utf8_and_modes();
  test_committed_buffer_rollover();
  puts("app_text host tests passed");
  return 0;
}
