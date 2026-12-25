#include "sign_filter.h"

#include <math.h>
#include <string.h>

// Threshold and margin comparisons intentionally operate on rounded integer percentages (0..100).
static uint8_t to_pct(float v)
{
    if (!isfinite(v) || v <= 0.0f) return 0;
    if (v >= 1.0f) return 100;
    int p = (int)(v * 100.0f + 0.5f);
    return (uint8_t)(p > 100 ? 100 : p);
}

static bool is_cmd_class(const sign_filter_t *f, int c)
{
    return c >= 0 && c < 64 && ((f->cmd_mask & (1ULL << (unsigned)c)) != 0ULL);
}

static void fill_status(sf_status_t *out, int cls, uint8_t p1, uint8_t p2, uint32_t held_us, uint8_t miss)
{
    if (!out) return;
    out->cls = cls;
    out->p1_pct = p1;
    out->p2_pct = p2;
    out->held_us = held_us;
    out->miss = miss;
}

void sign_filter_default_cfg(sign_filter_cfg_t *cfg)
{
    if (!cfg) return;
    cfg->alpha = 0.5f;
    cfg->enter_pct = 55;
    cfg->stay_pct = 40;
    cfg->margin_pct = 12;
    cfg->hold_us = 800000U;
    cfg->grace_frames = 2;
    cfg->stale_us = 700000U;
    cfg->cmd_enter_pct = 70;
    cfg->cmd_hold_us = 1200000U;
}

bool sign_filter_init(sign_filter_t *f, const sign_filter_cfg_t *cfg,
                      int n, int none_idx, uint64_t cmd_mask)
{
    if (!f || n < 1 || n > SF_MAX_CLASSES) return false;
    memset(f, 0, sizeof(*f));
    if (cfg) {
        f->cfg = *cfg;
    } else {
        sign_filter_default_cfg(&f->cfg);
    }
    if (!isfinite(f->cfg.alpha)) f->cfg.alpha = 0.5f;
    else if (f->cfg.alpha < 0.0f) f->cfg.alpha = 0.0f;
    else if (f->cfg.alpha > 1.0f) f->cfg.alpha = 1.0f;
    if (f->cfg.grace_frames > 254) f->cfg.grace_frames = 254;
    f->n = n;
    f->none_idx = (none_idx >= 0 && none_idx < n) ? none_idx : -1;
    f->cmd_mask = cmd_mask;
    sign_filter_reset(f);
    return true;
}

void sign_filter_reset(sign_filter_t *f)
{
    if (!f) return;
    memset(f->ema, 0, sizeof(f->ema));
    f->ema_valid = false;
    f->last_us = 0;
    f->hold_cls = -1;
    f->held_us = 0;
    f->miss = 0;
    f->latched = false;
    f->last_accepted = -1;
    f->unlatch_cnt = 0;
}

float sign_filter_renorm(float *p, int n, float min_mass)
{
    if (!p || n <= 0) return 0.0f;
    float s = 0.0f;
    for (int i = 0; i < n; i++) {
        if (isfinite(p[i]) && p[i] > 0.0f) s += p[i];
        else p[i] = 0.0f;
    }
    if (s >= min_mass && s < 0.999f) {
        const float k = 1.0f / s;
        for (int i = 0; i < n; i++) p[i] *= k;
    }
    return s;
}

static int sf_find_label(const char *const *labels, int n, const char *name)
{
    if (!labels || !name) return -1;
    for (int c = 0; c < n; c++) {
        if (labels[c] && strcmp(labels[c], name) == 0) return c;
    }
    return -1;
}

static bool sf_is_letter(const char *s)
{
    return s && s[0] >= 'A' && s[0] <= 'Z' && s[1] == '\0';
}

static bool sf_is_digit(const char *s)
{
    return s && s[0] >= '0' && s[0] <= '9' && s[1] == '\0';
}

bool sf_mode_map_init(sf_mode_map_t *mm, const char *const *labels, int n, uint64_t cmd_mask)
{
    static const char *const PAIRS_1TO1[SF_NUM_1TO1_PAIRS][2] = {
        {"D", "1"}, {"W", "6"}, {"O", "0"}, {"F", "9"}
    };
    static const char *const TWO_FINGER_LETS[SF_TWO_FINGER_N] = {"V", "U", "R", "K"};

    if (!mm || !labels || n < 1 || n > SF_MAX_CLASSES) return false;
    memset(mm, 0, sizeof(*mm));
    mm->n = n;
    mm->cmd_mask = cmd_mask;

    for (int i = 0; i < SF_NUM_1TO1_PAIRS; i++) {
        mm->pair_idx[i][0] = sf_find_label(labels, n, PAIRS_1TO1[i][0]);
        mm->pair_idx[i][1] = sf_find_label(labels, n, PAIRS_1TO1[i][1]);
    }
    mm->idx_2 = sf_find_label(labels, n, "2");
    for (int k = 0; k < SF_TWO_FINGER_N; k++) {
        mm->two_let[k] = sf_find_label(labels, n, TWO_FINGER_LETS[k]);
    }

    for (int c = 0; c < n; c++) {
        const char *lbl = labels[c];
        if (!lbl) continue;
        const bool let = sf_is_letter(lbl);
        const bool dig = sf_is_digit(lbl);
        const bool other = !let && !dig;  // control signs and NONE
        const uint64_t bit = 1ULL << (unsigned)c;
        if (other || dig) mm->allowed_mask[SF_MODE_NUM] |= bit;
        if (other || let || strcmp(lbl, "5") == 0) mm->allowed_mask[SF_MODE_VI_TELEX] |= bit;
        if (other || let) mm->allowed_mask[SF_MODE_VI] |= bit;
        if (other || let) mm->allowed_mask[SF_MODE_EN] |= bit;
    }
    return true;
}

float sf_mode_apply(const sf_mode_map_t *mm, int mode, float *prob)
{
    if (!mm || !prob || mm->n < 1 || mm->n > SF_MAX_CLASSES || mode < 0 || mode >= SF_MODE_COUNT) {
        return 0.0f;
    }

    float raw_cmd[SF_MAX_CLASSES];
    for (int c = 0; c < mm->n; c++) {
        prob[c] = (isfinite(prob[c]) && prob[c] > 0.0f) ? prob[c] : 0.0f;
        raw_cmd[c] = prob[c];
    }

    // 1. Merge 1-to-1 look-alike pairs (D/1, W/6, O/0, F/9) into active mode's side
    for (int i = 0; i < SF_NUM_1TO1_PAIRS; i++) {
        const int L = mm->pair_idx[i][0];
        const int D = mm->pair_idx[i][1];
        if (L < 0 || D < 0) continue;
        if (mode == SF_MODE_NUM) {
            prob[D] += prob[L];
            prob[L] = 0.0f;
        } else {
            prob[L] += prob[D];
            prob[D] = 0.0f;
        }
    }

    // 2. Disambiguate 2-finger upright signs:
    //    - NUM mode: merge upright 2-finger letters (V, U) into digit '2'.
    //    - Letter modes: distribute digit '2' proportionally across {V, U, R, K} when any 2-finger
    //      letter has signal (>= SF_TWO_FINGER_MIN), so '2' reinforces U/R/K instead of blindly
    //      boosting V; fall back to V when all 2-finger letters are at the quantization floor.
    if (mm->idx_2 >= 0) {
        if (mode == SF_MODE_NUM) {
            for (int k = 0; k < 2; k++) {
                const int lk = mm->two_let[k];
                if (lk >= 0) {
                    prob[mm->idx_2] += prob[lk];
                    prob[lk] = 0.0f;
                }
            }
        } else {
            const float p2 = prob[mm->idx_2];
            prob[mm->idx_2] = 0.0f;
            if (p2 > 0.0f) {
                float s_fam = 0.0f;
                for (int k = 0; k < SF_TWO_FINGER_N; k++) {
                    const int lk = mm->two_let[k];
                    if (lk >= 0) s_fam += prob[lk];
                }
                if (s_fam >= SF_TWO_FINGER_MIN) {
                    const float scale2 = p2 / s_fam;
                    for (int k = 0; k < SF_TWO_FINGER_N; k++) {
                        const int lk = mm->two_let[k];
                        if (lk >= 0) prob[lk] += prob[lk] * scale2;
                    }
                } else if (mm->two_let[0] >= 0) {
                    prob[mm->two_let[0]] += p2;
                }
            }
        }
    }

    // 3. Zero classes outside the active mode and gate-renormalize while keeping raw command probs
    const uint64_t allow = mm->allowed_mask[mode];
    for (int c = 0; c < mm->n; c++) {
        if ((allow & (1ULL << (unsigned)c)) == 0ULL) prob[c] = 0.0f;
    }
    const float mass = sign_filter_renorm(prob, mm->n, SF_MODE_MIN_MASS);
    const uint64_t restore = mm->cmd_mask & allow;
    for (int c = 0; c < mm->n; c++) {
        if ((restore & (1ULL << (unsigned)c)) != 0ULL) prob[c] = raw_cmd[c];
    }
    return mass;
}

sf_event_t sign_filter_update(sign_filter_t *f, const float *prob, int64_t now_us, sf_status_t *out)
{
    if (!f || !prob || f->n < 1 || f->n > SF_MAX_CLASSES) {
        fill_status(out, -1, 0, 0, 0, 0);
        return SF_EV_NONE;
    }

    // 0. Sanitize inputs
    float p[SF_MAX_CLASSES];
    for (int i = 0; i < f->n; i++) {
        p[i] = (isfinite(prob[i]) && prob[i] > 0.0f) ? prob[i] : 0.0f;
    }

    // 1. Timing & EMA
    const int64_t raw_dt = now_us - f->last_us;
    f->last_us = now_us;
    uint32_t dt = 0;
    bool seeded = false;
    if (!f->ema_valid || raw_dt < 0 || raw_dt > (int64_t)f->cfg.stale_us) {
        memcpy(f->ema, p, (size_t)f->n * sizeof(float));
        f->ema_valid = true;
        dt = 0;
        seeded = true;
    } else {
        dt = (uint32_t)raw_dt;
        const float a = f->cfg.alpha;
        const float b = 1.0f - a;
        for (int i = 0; i < f->n; i++) {
            f->ema[i] = a * p[i] + b * f->ema[i];
        }
    }

    // 2. Rank top-1 and top-2 from EMA (ties go to lowest index)
    int c1 = 0, c2 = -1;
    for (int i = 1; i < f->n; i++) {
        if (f->ema[i] > f->ema[c1]) {
            c2 = c1;
            c1 = i;
        } else if (c2 < 0 || f->ema[i] > f->ema[c2]) {
            c2 = i;
        }
    }
    const uint8_t p1 = to_pct(f->ema[c1]);
    const uint8_t p2 = (c2 >= 0) ? to_pct(f->ema[c2]) : 0;

    // Seed frame drops any active hold and returns RELEASE without starting a new hold
    if (seeded && f->hold_cls >= 0) {
        const int dropped = f->hold_cls;
        const uint32_t prev_held = f->held_us;
        const uint8_t prev_miss = f->miss;
        f->hold_cls = -1;
        f->held_us = 0;
        f->miss = 0;
        fill_status(out, dropped, p1, p2, prev_held, prev_miss);
        return SF_EV_RELEASE;
    }

    // 3. Unlatch (every frame while latched)
    if (f->latched) {
        if (c1 != f->last_accepted || p1 < f->cfg.stay_pct) {
            if (f->unlatch_cnt < 255) f->unlatch_cnt++;
            if ((int)f->unlatch_cnt > (int)f->cfg.grace_frames) {
                f->latched = false;
                f->last_accepted = -1;
                f->unlatch_cnt = 0;
            }
        } else {
            f->unlatch_cnt = 0;
        }
    }

    // 4. Holding state
    if (f->hold_cls >= 0) {
        const bool is_cmd = is_cmd_class(f, f->hold_cls);
        const uint32_t target_hold = is_cmd ? f->cfg.cmd_hold_us : f->cfg.hold_us;
        const bool fresh_ok = !is_cmd || to_pct(p[f->hold_cls]) >= f->cfg.stay_pct;
        if (c1 == f->hold_cls && p1 >= f->cfg.stay_pct && fresh_ok) {
            if (f->miss == 0) f->held_us += dt;  // do not credit miss-to-recovery interval
            f->miss = 0;
            if (f->held_us >= target_hold) {
                const int acc_cls = f->hold_cls;
                const uint32_t acc_held = f->held_us;
                f->latched = true;
                f->last_accepted = acc_cls;
                f->unlatch_cnt = 0;
                f->hold_cls = -1;
                f->held_us = 0;
                f->miss = 0;
                fill_status(out, acc_cls, p1, p2, acc_held, 0);
                return SF_EV_ACCEPT;
            }
            fill_status(out, f->hold_cls, p1, p2, f->held_us, f->miss);
            return SF_EV_NONE;
        }
        if (f->miss < 255) f->miss++;
        if ((int)f->miss > (int)f->cfg.grace_frames) {
            const int rel_cls = f->hold_cls;
            const uint32_t rel_held = f->held_us;
            const uint8_t rel_miss = f->miss;
            f->hold_cls = -1;
            f->held_us = 0;
            f->miss = 0;
            fill_status(out, rel_cls, p1, p2, rel_held, rel_miss);
            return SF_EV_RELEASE;
        }
        fill_status(out, f->hold_cls, p1, p2, f->held_us, f->miss);
        return SF_EV_NONE;
    }

    // 5. Not holding: check start conditions
    const uint8_t enter = is_cmd_class(f, c1) ? f->cfg.cmd_enter_pct : f->cfg.enter_pct;
    if (c1 != f->none_idx &&
        p1 >= enter &&
        (int)p1 - (int)p2 >= (int)f->cfg.margin_pct &&
        !(f->latched && c1 == f->last_accepted)) {
        f->hold_cls = c1;
        f->held_us = 0;
        f->miss = 0;
        fill_status(out, f->hold_cls, p1, p2, 0, 0);
        return SF_EV_HOLDING;
    }

    fill_status(out, -1, p1, p2, 0, 0);
    return SF_EV_NONE;
}
