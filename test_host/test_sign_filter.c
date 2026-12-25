#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "sign_filter.h"

#define N_CLS     38
#define IDX_E     4
#define IDX_K     9
#define IDX_OK    34
#define IDX_DEL   35
#define IDX_SPACE 36
#define IDX_NONE  37
#define STEP_US   200000LL

static void make_prob(float *p, int cls, float v)
{
    memset(p, 0, N_CLS * sizeof(float));
    p[cls] = v;
    if (cls != IDX_NONE && v < 1.0f) p[IDX_NONE] = 1.0f - v;
}

static void init_default(sign_filter_t *f)
{
    sign_filter_cfg_t cfg;
    sign_filter_default_cfg(&cfg);
    uint64_t cmd = (1ULL << IDX_OK) | (1ULL << IDX_DEL) | (1ULL << IDX_SPACE);
    assert(sign_filter_init(f, &cfg, N_CLS, IDX_NONE, cmd));
}

int main(void)
{
    sign_filter_t f;
    sf_status_t st;
    float p[N_CLS];
    int64_t t;

    // (a) Steady class at 70% gives ACCEPT at >= 800 ms
    init_default(&f);
    t = 1000000LL;
    make_prob(p, IDX_E, 0.70f);
    assert(sign_filter_update(&f, p, t, &st) == SF_EV_HOLDING);
    assert(st.cls == IDX_E && st.held_us == 0);
    for (int i = 0; i < 3; i++) {
        t += STEP_US;
        assert(sign_filter_update(&f, p, t, &st) == SF_EV_NONE);
    }
    t += STEP_US;  // 800 ms accumulated
    assert(sign_filter_update(&f, p, t, &st) == SF_EV_ACCEPT);
    assert(st.cls == IDX_E && st.held_us >= 800000U);

    // (b) Pattern 70, 70, 35, 70, 70, 70 (one dip, no exact 0.50 tie) still gives ACCEPT
    init_default(&f);
    t = 1000000LL;
    const float pat_b[] = {0.70f, 0.70f, 0.35f, 0.70f, 0.70f, 0.70f, 0.70f};
    bool got_accept = false;
    for (size_t i = 0; i < sizeof(pat_b) / sizeof(pat_b[0]); i++, t += STEP_US) {
        make_prob(p, IDX_E, pat_b[i]);
        sf_event_t ev = sign_filter_update(&f, p, t, &st);
        assert(ev != SF_EV_RELEASE);
        if (ev == SF_EV_ACCEPT) { got_accept = true; break; }
    }
    assert(got_accept);

    // (c) Three frames on NONE give RELEASE
    init_default(&f);
    t = 1000000LL;
    make_prob(p, IDX_E, 0.80f);
    assert(sign_filter_update(&f, p, t, &st) == SF_EV_HOLDING);
    make_prob(p, IDX_NONE, 0.90f);
    t += STEP_US; assert(sign_filter_update(&f, p, t, &st) == SF_EV_NONE);
    t += STEP_US; assert(sign_filter_update(&f, p, t, &st) == SF_EV_NONE);
    t += STEP_US; assert(sign_filter_update(&f, p, t, &st) == SF_EV_RELEASE);

    // (d) Gap > 700 ms gives RELEASE and reseeds state
    init_default(&f);
    t = 1000000LL;
    make_prob(p, IDX_E, 0.80f);
    assert(sign_filter_update(&f, p, t, &st) == SF_EV_HOLDING);
    t += 800000LL;  // > stale_us (700 ms)
    assert(sign_filter_update(&f, p, t, &st) == SF_EV_RELEASE);
    assert(f.hold_cls == -1 && f.ema_valid);

    // (e) Cmd class at 65% never starts; at 80% needs >= 1.2 s
    init_default(&f);
    t = 1000000LL;
    make_prob(p, IDX_OK, 0.65f);
    for (int i = 0; i < 8; i++, t += STEP_US) {
        assert(sign_filter_update(&f, p, t, &st) == SF_EV_NONE);
    }
    sign_filter_reset(&f);
    t = 1000000LL;
    make_prob(p, IDX_OK, 0.80f);
    assert(sign_filter_update(&f, p, t, &st) == SF_EV_HOLDING);
    for (int i = 0; i < 5; i++) {  // 200..1000 ms -> not yet 1200 ms
        t += STEP_US;
        assert(sign_filter_update(&f, p, t, &st) == SF_EV_NONE);
    }
    t += STEP_US;  // 1200 ms
    assert(sign_filter_update(&f, p, t, &st) == SF_EV_ACCEPT);
    assert(st.cls == IDX_OK && st.held_us >= 1200000U);

    // (f) Same letter held on after ACCEPT never re-accepts
    for (int i = 0; i < 10; i++) {
        t += STEP_US;
        assert(sign_filter_update(&f, p, t, &st) == SF_EV_NONE);
    }

    // (g) After 3 NONE frames the same letter re-accepts
    make_prob(p, IDX_NONE, 0.95f);
    for (int i = 0; i < 3; i++) {
        t += STEP_US;
        assert(sign_filter_update(&f, p, t, &st) == SF_EV_NONE);
    }
    assert(!f.latched);
    make_prob(p, IDX_OK, 0.85f);
    bool reaccepted = false;
    for (int i = 0; i < 10; i++) {
        t += STEP_US;
        if (sign_filter_update(&f, p, t, &st) == SF_EV_ACCEPT) { reaccepted = true; break; }
    }
    assert(reaccepted);

    // (h) NONE at 90% never holds
    init_default(&f);
    t = 1000000LL;
    make_prob(p, IDX_NONE, 0.90f);
    for (int i = 0; i < 10; i++, t += STEP_US) {
        assert(sign_filter_update(&f, p, t, &st) == SF_EV_NONE);
    }

    // (i) NaN or -inf causes no crash and no accept
    init_default(&f);
    t = 1000000LL;
    memset(p, 0, sizeof(p));
    p[IDX_E] = NAN;
    p[IDX_K] = -INFINITY;
    for (int i = 0; i < 6; i++, t += STEP_US) {
        sf_event_t ev = sign_filter_update(&f, p, t, &st);
        assert(ev == SF_EV_NONE);
    }

    // (j) init(n = 49) returns false
    assert(!sign_filter_init(&f, NULL, 49, IDX_NONE, 0));

    // (k) renorm gated at min_mass = 0.5f
    memset(p, 0, sizeof(p));
    p[IDX_K] = 0.15f;
    p[IDX_NONE] = 0.05f;
    p[IDX_E] = 0.05f;
    float s1 = sign_filter_renorm(p, N_CLS, 0.5f);
    assert(fabsf(s1 - 0.25f) < 1e-4f);
    assert(fabsf(p[IDX_K] - 0.15f) < 1e-6f);  // unchanged

    memset(p, 0, sizeof(p));
    p[IDX_K] = 0.60f;
    p[IDX_NONE] = 0.20f;
    float s2 = sign_filter_renorm(p, N_CLS, 0.5f);
    assert(fabsf(s2 - 0.80f) < 1e-4f);
    float sum = 0.0f;
    for (int i = 0; i < N_CLS; i++) sum += p[i];
    assert(fabsf(sum - 1.0f) < 1e-4f);

    // (l) grace_frames = 255 clamped to 254 -> releases after 255 misses
    sign_filter_cfg_t gcfg;
    sign_filter_default_cfg(&gcfg);
    gcfg.grace_frames = 255;
    assert(sign_filter_init(&f, &gcfg, N_CLS, IDX_NONE, 0));
    assert(f.cfg.grace_frames == 254);
    t = 1000000LL;
    make_prob(p, IDX_E, 0.80f);
    assert(sign_filter_update(&f, p, t, &st) == SF_EV_HOLDING);
    make_prob(p, IDX_NONE, 0.90f);
    for (int i = 0; i < 254; i++) {
        t += STEP_US;
        assert(sign_filter_update(&f, p, t, &st) == SF_EV_NONE);
    }
    t += STEP_US;  // 255th miss -> RELEASE
    assert(sign_filter_update(&f, p, t, &st) == SF_EV_RELEASE);

    // (m) sf_mode_map_t + sf_mode_apply: D/1 pair, proportional 2-finger routing (U/R/K vs V),
    //     min_mass=0.25f mode renorm, and raw command probability preservation
    static const char *const LABELS[N_CLS] = {
        "A","B","C","D","E","F","G","H","I","K","L","M","N","O","P","Q","R","S","T","U","V","W","X","Y",
        "0","1","2","3","4","5","6","7","8","9","XAC_NHAN","XOA","KHOANG_TRANG","NONE"
    };
    uint64_t cmd_m = (1ULL << IDX_OK) | (1ULL << IDX_DEL) | (1ULL << IDX_SPACE);
    sf_mode_map_t mm;
    assert(sf_mode_map_init(&mm, LABELS, N_CLS, cmd_m));

    // m1: D + 1 merges into D in letter modes and into 1 in NUM mode
    memset(p, 0, sizeof(p));
    p[3] = 0.22f;   // D
    p[25] = 0.48f;  // 1
    p[IDX_NONE] = 0.30f;
    float m1 = sf_mode_apply(&mm, SF_MODE_VI_TELEX, p);
    assert(fabsf(m1 - 1.0f) < 1e-4f);
    assert(fabsf(p[3] - 0.70f) < 1e-4f && p[25] == 0.0f);

    memset(p, 0, sizeof(p));
    p[3] = 0.42f;   // D
    p[25] = 0.30f;  // 1
    p[IDX_NONE] = 0.28f;
    assert(fabsf(sf_mode_apply(&mm, SF_MODE_NUM, p) - 1.0f) < 1e-4f);
    assert(fabsf(p[25] - 0.72f) < 1e-4f && p[3] == 0.0f);

    // m2: '2' reinforces U (not stolen by V!) when U > V; falls back to V when 2-finger letters < 5%
    memset(p, 0, sizeof(p));
    p[19] = 0.26f;  // U
    p[20] = 0.04f;  // V
    p[26] = 0.40f;  // 2
    p[32] = 0.20f;  // 8 (zeroed in TELEX -> mass = 0.80 -> renorm!)
    p[IDX_NONE] = 0.10f;
    float m2 = sf_mode_apply(&mm, SF_MODE_VI_TELEX, p);
    assert(fabsf(m2 - 0.80f) < 1e-4f);
    assert(p[19] > 0.75f && p[20] < 0.15f);

    memset(p, 0, sizeof(p));
    p[9] = 0.004f;  // K = 1 int8 LSB noise (< SF_TWO_FINGER_MIN)
    p[26] = 0.65f;  // 2
    p[IDX_NONE] = 0.346f;
    sf_mode_apply(&mm, SF_MODE_EN, p);
    assert(fabsf(p[20] - 0.65f) < 1e-4f && fabsf(p[9] - 0.004f) < 1e-4f);

    // m3: T at 24% raw with digit '8' eating 65% (mass = 0.35 >= 0.25) renormalizes cleanly;
    //     pure '4' noise at 89% (mass = 0.11 < 0.25) refuses to renormalize; command XOA is never inflated
    memset(p, 0, sizeof(p));
    p[18] = 0.24f;  // T
    p[32] = 0.65f;  // 8
    p[IDX_DEL] = 0.06f;
    p[IDX_NONE] = 0.05f;
    float m3 = sf_mode_apply(&mm, SF_MODE_VI_TELEX, p);
    assert(fabsf(m3 - 0.35f) < 1e-4f);
    assert(fabsf(p[18] - (0.24f / 0.35f)) < 1e-4f);
    assert(fabsf(p[IDX_DEL] - 0.06f) < 1e-5f);  // raw command probability preserved!

    memset(p, 0, sizeof(p));
    p[28] = 0.89f;  // 4
    p[1] = 0.03f;   // B
    p[IDX_NONE] = 0.08f;
    float m4 = sf_mode_apply(&mm, SF_MODE_EN, p);
    assert(fabsf(m4 - 0.11f) < 1e-4f);
    assert(fabsf(p[1] - 0.03f) < 1e-5f);  // NOT inflated!

    // m5: If V is absent from model labels and 2-finger signal < 5%, '2' is NOT routed into U
    static const char *const LABELS_NO_V[N_CLS] = {
        "A","B","C","D","E","F","G","H","I","K","L","M","N","O","P","Q","R","S","T","U","_","W","X","Y",
        "0","1","2","3","4","5","6","7","8","9","XAC_NHAN","XOA","KHOANG_TRANG","NONE"
    };
    sf_mode_map_t mm_nov;
    assert(sf_mode_map_init(&mm_nov, LABELS_NO_V, N_CLS, cmd_m));
    assert(mm_nov.two_let[0] == -1 && mm_nov.two_let[1] == 19);
    memset(p, 0, sizeof(p));
    p[19] = 0.01f;  // U < SF_TWO_FINGER_MIN (0.05f)
    p[26] = 0.80f;  // 2
    p[IDX_NONE] = 0.19f;
    float m5 = sf_mode_apply(&mm_nov, SF_MODE_EN, p);
    assert(fabsf(m5 - 0.20f) < 1e-4f);
    assert(fabsf(p[19] - 0.01f) < 1e-5f);  // U untouched below min_mass & without V!

    printf("ALL 13 sign_filter TESTS (a..m) PASSED!\n");
    return 0;
}
