/* Text assembly and Vietnamese Telex input.
 * Plain C with no ESP-IDF dependency (can be tested on a PC).
 */
#pragma once
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// Input modes, in the order of the web buttons and of the BOOT button cycle. Letters and digits
// never mix: a letter mode accepts only letters, the number mode only digits.
typedef enum {
  TEXT_MODE_NUM = 0,       // digits
  TEXT_MODE_VI_TELEX = 1,  // Vietnamese with Telex: AA -> Â, W -> Ư, S F R X = acute grave hook tilde,
                           // the 5 sign = dot-below (J is a motion sign, not in the model)
  TEXT_MODE_VI = 2,        // Vietnamese letters typed as-is (W stays W, spoken "vê kép")
  TEXT_MODE_EN = 3,        // English letters typed as-is, spoken in English
  TEXT_MODE_COUNT
} text_mode_t;

// What a key did to the word being typed (Telex mode), so the speaker can say it
typedef enum {
  TEXT_FX_KEY = 0,     // the key was added as it is
  TEXT_FX_TONE_SAC,    // a tone was set (same order as the Telex tones 1..5)
  TEXT_FX_TONE_HUYEN,
  TEXT_FX_TONE_HOI,
  TEXT_FX_TONE_NGA,
  TEXT_FX_TONE_NANG,
  TEXT_FX_A_BREVE,     // a letter got a mark: Ă Â Ê Ô Ơ Ư Đ
  TEXT_FX_A_CIRC,
  TEXT_FX_E_CIRC,
  TEXT_FX_O_CIRC,
  TEXT_FX_O_HORN,
  TEXT_FX_U_HORN,
  TEXT_FX_D_STROKE,
  TEXT_FX_TONE_CLEARED, // repeated tone key removed the tone (e.g. second '5')
  TEXT_FX_IGNORED,      // key had no effect (e.g. '5' in Telex with no vowel yet)
} text_fx_t;

void text_reset(void);                 // clear all text
void text_set_mode(text_mode_t m);     // commit the word being typed, then switch mode
text_mode_t text_get_mode(void);
const char *text_mode_name(text_mode_t m);

text_fx_t text_key(char k);            // append one key: 'A'..'Z', '0'..'9'; returns its Telex effect
void text_space(void);                 // commit the word being typed and add a space
void text_delete(void);                // delete the last key of the word being typed, or the last committed character if it is empty
void text_confirm(char *word_out, size_t n);  // commit the word being typed and add a space; returns the committed word (UTF-8)

// Committed text (UTF-8) and the word being typed (Telex already applied)
const char *text_committed(void);
void text_current_word(char *out, size_t n);

#ifdef __cplusplus
}
#endif
