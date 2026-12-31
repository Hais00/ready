/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Sticks: compares the C port with golden vectors of the DualSenseMapper code
 * and checks what this API promises beyond it. Settings and stick paths come
 * from the small generator below, the fixture holds only the expected results.
 *
 *   clang -std=gnu11 -O2 -Wall -Wextra -I Sources/ReadyInput/include \
 *     Tests/ReadyInputTests/stick_test.c Sources/ReadyInput/ready_stick*.c -o stick_test
 *   ./stick_test Tests/ReadyInputTests/stick_golden.txt
 */
#include "ready_input_stick.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* The generator must give the same bits as the C# one. */
#pragma STDC FP_CONTRACT OFF

#define TOLERANCE 1e-5f

static int failures, checks;
static const char *scope = "";

#define CHECK(condition) do { \
    checks++; \
    if (!(condition) && ++failures <= 20) printf("FAIL %s:%d [%s] %s\n", __FILE__, __LINE__, scope, #condition); \
} while (0)

/* Expected values ------------------------------------------------------------------ */

static FILE *golden;
static int stride = 1;
static float worst;
static long compared, different, skipped;
/* The stages with memory are Ready's own (ready_stick.c): what the mapper gave there is
 * read and not compared. */
static bool own;

static const char *token(void) {
    static char text[32];
    if (fscanf(golden, "%31s", text) != 1) {
        printf("FAIL [%s] the fixture ended early\n", scope);
        exit(1);
    }
    return text;
}

static float golden_float(void) {
    union { uint32_t bits; float value; } u = { (uint32_t)strtoul(token(), NULL, 16) };
    return u.value;
}
static int golden_int(void) { return (int)strtol(token(), NULL, 10); }

static void expect_float(float value, const char *what) {
    float expected = golden_float(), error = fabsf(value - expected);
    if (own) { skipped++; return; }
    compared++;
    checks++;
    if (value != expected) different++;
    if (error > worst) worst = error;
    /* Radii of the map are raw units, up to 150: the tolerance is relative there. */
    if (!(error <= TOLERANCE * fmaxf(1.0f, fabsf(expected))) && ++failures <= 20)
        printf("FAIL [%s] %s: %.9g, mapper %.9g\n", scope, what, value, expected);
}

static void expect_int(int value, const char *what) {
    int expected = golden_int();
    if (own) { skipped++; return; }
    checks++;
    if (value != expected && ++failures <= 20) printf("FAIL [%s] %s: %d, mapper %d\n", scope, what, value, expected);
}

static void expect_floats(const float *values, int count, const char *what) {
    for (int i = 0; i < count; i += stride) expect_float(values[i], what);
}
static void expect_ints(const int *values, int count, const char *what) {
    for (int i = 0; i < count; i += stride) expect_int(values[i], what);
}

/* Generator: the same as the one that wrote the fixture ------------------------------ */

typedef struct { uint32_t s; } rng;

static uint32_t rng_next(rng *r) {
    r->s ^= r->s << 13;
    r->s ^= r->s >> 17;
    r->s ^= r->s << 5;
    return r->s;
}
static rng rng_make(uint32_t seed) {
    rng r = { seed * 2654435761u ^ 0x9E3779B9u };
    if (!r.s) r.s = 1;
    for (int i = 0; i < 8; i++) rng_next(&r);
    return r;
}
static int below(rng *r, int n) { return (int)(rng_next(r) % (uint32_t)n); }
static float unit(rng *r) { return (float)below(r, 1001) / 1000.0f; }
static int limit(int v, int low, int high) { return v < low ? low : v > high ? high : v; }

/* Positions in 1/256 of a raw unit. */
typedef struct { int x, y, kind, left, len, sx, sy, tx, ty, cx, cy; } motion;

static void motion_step(motion *m, rng *r) {
    if (m->left == 0) {
        m->kind = below(r, 6);
        m->left = m->len = 8 + below(r, 56);
        m->sx = m->x;
        m->sy = m->y;
        m->tx = below(r, 65281);
        m->ty = below(r, 65281);
        if (below(r, 2) == 0) m->tx = m->tx < 32640 ? 0 : 65280;
        else m->ty = m->ty < 32640 ? 0 : 65280;
        m->cx = below(r, 2) == 0 ? 32000 : 9000 + below(r, 20000);
        m->cy = 0;
    }
    int t = m->len - m->left, half = m->len / 2, d = t <= half ? t : m->len - t;
    switch (m->kind) {
    case 0:
        m->x = 32768 + below(r, 1025) - 512;
        m->y = 32768 + below(r, 1025) - 512;
        break;
    case 1:
        m->cx -= m->cy >> 3;
        m->cy += m->cx >> 3;
        m->x = 32768 + m->cx;
        m->y = 32768 + m->cy;
        break;
    case 2:
        m->x = 32768 + (m->tx - 32768) * d / half;
        m->y = 32768 + (m->ty - 32768) * d / half;
        break;
    case 3:
        m->x += below(r, 2049) - 1024;
        m->y += below(r, 2049) - 1024;
        break;
    case 4:
        m->x = m->sx + (m->tx - m->sx) * (t + 1) / m->len;
        m->y = m->sy + (m->ty - m->sy) * (t + 1) / m->len;
        break;
    default:
        m->x = below(r, 65281);
        m->y = below(r, 65281);
        break;
    }
    m->x = limit(m->x, 0, 65280);
    m->y = limit(m->y, 0, 65280);
    m->left--;
}

static void random_options(ready_stick_settings *s, int bits, rng *r) {
    s->mode = (ready_deadzone_mode)(bits & 3);
    s->curve = (ready_curve)(bits >> 2 & 3);
    s->smoothing = bits >> 4 & 1;
    s->angular_filter = bits >> 5 & 1;
    s->angular_filter_adaptive = bits >> 6 & 1;
    s->natural_outer_curve = bits >> 7 & 1;
    s->scaled = bits >> 8 & 1;
    s->bidirectional = bits >> 9 & 1;
    s->bidirectional_angular = bits >> 10 & 1;
    float u = unit(r);
    int kind = below(r, 4);
    s->deadzone = kind == 0 ? 0.0f : kind == 1 ? 0.1f : kind == 2 ? u * 0.5f : u;
    u = unit(r);
    s->anti_deadzone = below(r, 2) == 0 ? 0.0f : u * 0.5f;
    s->smoothing_factor = unit(r);
    u = unit(r);
    kind = below(r, 5);
    s->sensitivity = kind == 0 ? 0.0f : kind == 1 ? 9.0f : kind == 2 ? 1.0f : 0.25f + u * 4.75f;
    u = unit(r);
    kind = below(r, 3);
    s->radial_gain = kind == 0 ? 1.0f : kind == 1 ? 0.0f : 0.5f + u * 4.0f;
    u = unit(r);
    kind = below(r, 3);
    s->outer_deadzone = kind == 0 ? 0.0f : kind == 1 ? u : u * 0.5f;
    u = unit(r);
    s->angle_snapping = below(r, 2) == 0 ? 0.0f : u * 20.0f;
    u = unit(r);
    kind = below(r, 3);
    s->backlash = kind == 0 ? 0.0f : kind == 1 ? 0.3f : u * 0.2f;
    u = unit(r);
    s->return_aggressiveness = below(r, 3) == 0 ? 0.0f : u * 2.0f - 1.0f;
    s->angular_filter_strength = unit(r);
    s->bidirectional_strength = unit(r);
    s->bidirectional_angular_strength = unit(r);
}

static void random_table(float *values, int count, int kind, rng *r) {
    for (int i = 0; i < count; i++) values[i] = kind == 0 ? 0.0f : 0.5f + unit(r) * 1.5f;
}

static void random_calibration(ready_stick_settings *s, rng *r) {
    ready_stick_settings blank;
    ready_stick_settings_default(&blank);
    int kind = below(r, 6);
    s->center_calibrated = false;
    s->center_x = s->center_y = 128.0f;
    if (kind != 0) {
        s->center_x = (float)(120 + below(r, 17));
        s->center_y = (float)(120 + below(r, 17));
        s->center_calibrated = below(r, 2) == 0;
    }
    s->min_x = s->min_y = 0;
    s->max_x = s->max_y = 255;
    s->auto_calibrate = below(r, 3) == 0;
    if (s->auto_calibrate) {
        s->min_x = 20 + below(r, 40);
        s->max_x = 190 + below(r, 40);
        s->min_y = 20 + below(r, 40);
        s->max_y = 190 + below(r, 40);
    }
    memcpy(s->map, blank.map, sizeof s->map);
    memcpy(s->map_filled, blank.map_filled, sizeof s->map_filled);
    float m = 127.0f;
    for (int i = 0; i < READY_STICK_MAP && kind >= 2; i++) {
        m += (float)below(r, 201) / 100.0f - 1.0f;
        if (m < 90.0f) m = 90.0f;
        if (m > 147.0f) m = 147.0f;
        s->map[i] = kind == 4 ? 64.0f : m;
    }
    s->circularity_calibrated = kind == 2;
    s->map_filled_present = kind == 2 || kind == 5;
    for (int i = 0; i < READY_STICK_MAP && s->map_filled_present; i++) s->map_filled[i] = below(r, 4) != 0;

    int magnitude = below(r, 3), angular = below(r, 3);
    random_table(s->outbound, READY_STICK_GAIN_BINS, magnitude, r);
    random_table(s->inbound, READY_STICK_GAIN_BINS, magnitude, r);
    random_table(s->angular_outbound, READY_STICK_SECTORS, angular, r);
    random_table(s->angular_inbound, READY_STICK_SECTORS, angular, r);
    s->bidirectional_calibrated = magnitude == 1;
    s->bidirectional_angular_calibrated = angular == 1;
    float u = unit(r);
    s->bidirectional_quality = below(r, 2) == 0 ? 0.0f : u;
}

/* Comparison with the mapper ------------------------------------------------------------ */

static bool with_memory(ready_stick *stick) {
    ready_stick_settings s;
    ready_stick_export(stick, &s);
    return s.smoothing || s.angular_filter || s.bidirectional || s.bidirectional_angular || s.return_aggressiveness != 0.0f;
}

static void play(ready_stick *stick, motion *m, rng *r, int samples, bool fractional) {
    const bool before = own;
    own = own || with_memory(stick);
    for (int i = 0; i < samples; i++) {
        motion_step(m, r);
        float x, y;
        if (fractional) ready_stick_process(stick, (float)m->x / 256.0f, (float)m->y / 256.0f, &x, &y);
        else ready_stick_process(stick, (float)(m->x / 256), (float)(m->y / 256), &x, &y);
        if (i % stride) continue;
        expect_float(x, "x");
        expect_float(y, "y");
    }
    own = before;
}

static void expect_state(ready_stick *stick) {
    ready_stick_settings s;
    ready_stick_export(stick, &s);
    expect_int(s.center_calibrated, "center calibrated");
    expect_int(s.circularity_calibrated, "circularity calibrated");
    expect_int((int)s.center_x, "center x");
    expect_int((int)s.center_y, "center y");
    expect_int(s.min_x, "min x");
    expect_int(s.max_x, "max x");
    expect_int(s.min_y, "min y");
    expect_int(s.max_y, "max y");
    expect_int(s.bidirectional, "magnitude table on");
    expect_int(s.bidirectional_calibrated, "magnitude table measured");
    expect_int(s.bidirectional_angular, "angular table on");
    expect_int(s.bidirectional_angular_calibrated, "angular table measured");
    expect_float(s.bidirectional_quality, "quality");
    expect_float(s.sensitivity, "sensitivity");
    expect_float(s.radial_gain, "radial gain");
    expect_float(s.return_aggressiveness, "return");
    /* Here a finished capture is reported too, the mapper marks only auto-expand. */
    bool expanded = golden_int(), dirty = ready_stick_take_dirty(stick);
    CHECK(own || dirty || !expanded);
    CHECK(!ready_stick_take_dirty(stick));

    int filled[READY_STICK_MAP];
    for (int i = 0; i < READY_STICK_MAP; i++) filled[i] = s.map_filled[i];
    expect_floats(s.map, READY_STICK_MAP, "map");
    expect_ints(filled, READY_STICK_MAP, "map filled");
    expect_floats(s.outbound, READY_STICK_GAIN_BINS, "outbound");
    expect_floats(s.inbound, READY_STICK_GAIN_BINS, "inbound");
    expect_floats(s.angular_outbound, READY_STICK_SECTORS, "angular outbound");
    expect_floats(s.angular_inbound, READY_STICK_SECTORS, "angular inbound");
}

/* A profile, then the sliders moved under a running stick, then another profile. */
static void compare_processing(ready_stick *stick, int id, int samples) {
    rng r = rng_make((uint32_t)id);
    motion m = { .x = 32768, .y = 32768, .len = 1 };
    bool fractional = below(&r, 3) == 0;
    ready_stick_settings s, live;
    ready_stick_settings_default(&s);
    ready_stick_init(stick);

    random_options(&s, id, &r);
    random_calibration(&s, &r);
    if (fractional) s.auto_calibrate = false;
    ready_stick_apply(stick, &s);
    play(stick, &m, &r, samples / 4, fractional);

    int bits = id ^ below(&r, 2048);
    ready_stick_export(stick, &live);
    random_options(&live, bits, &r);
    ready_stick_apply(stick, &live);
    play(stick, &m, &r, samples / 4, fractional);

    random_options(&s, id, &r);
    random_calibration(&s, &r);
    if (fractional) s.auto_calibrate = false;
    ready_stick_apply(stick, &s);
    play(stick, &m, &r, samples / 2, fractional);
    expect_state(stick);
}

static void feed(ready_stick *stick, int x, int y) {
    float a, b;
    ready_stick_process(stick, (float)x, (float)y, &a, &b);
}

static void compare_wizard(ready_stick *stick, int id, int samples) {
    rng r = rng_make((uint32_t)id + 1000000u);
    motion m = { .x = 32768, .y = 32768, .len = 1 };
    ready_stick_settings s;
    ready_capture_snapshot snapshot;
    ready_stick_settings_default(&s);
    ready_stick_init(stick);
    int bits = below(&r, 2048);
    random_options(&s, bits, &r);
    random_calibration(&s, &r);
    ready_stick_apply(stick, &s);
    ready_stick_take_dirty(stick);

    if (id % 2 == 1) {
        bool disagree = id % 4 == 3;
        ready_stick_capture_begin(stick, READY_CAPTURE_CENTER);
        int qx = 122 + below(&r, 12), qy = 122 + below(&r, 12);
        for (int session = 0; session < 6;) {
            CHECK(!ready_stick_capture_finish(stick, NULL));
            int bx = qx + (disagree ? session % 3 * 20 : 0);
            int rest = below(&r, 5) == 0 && !disagree ? 20 : 100 + below(&r, 60);
            int noise = disagree ? 1 : 1 + below(&r, 5);
            for (int i = 0; i < 40; i++) {
                motion_step(&m, &r);
                feed(stick, m.x / 256, m.y / 256);
            }
            for (int i = 0; i < rest; i++) {
                int x = bx + below(&r, noise) - noise / 2, y = qy + below(&r, noise) - noise / 2;
                feed(stick, x, y);
            }
            ready_stick_capture_snapshot(stick, &snapshot);
            bool stable = ready_stick_capture_center_session(stick);
            CHECK(snapshot.center_stable == stable);
            expect_int(stable, "center stable");
            if (stable) {
                expect_int((int)snapshot.center_x, "session x");
                expect_int((int)snapshot.center_y, "session y");
                session++;
            }
            ready_stick_capture_snapshot(stick, &snapshot);
            expect_int(snapshot.center_sessions, "sessions");
        }
        CHECK(ready_stick_capture_finish(stick, NULL));
        ready_stick_export(stick, &s);
        expect_int((int)s.center_x, "center x");
        expect_int((int)s.center_y, "center y");
    }

    ready_stick_capture_begin(stick, READY_CAPTURE_CIRCULARITY);
    const bool memory = with_memory(stick);
    int vx = 30000 + below(&r, 6000), vy = 0, done = 0;
    for (int turn = 0; turn < 12; turn++) {
        for (int i = 0; i < 70; i++) {
            vx -= vy >> 5;
            vy += vx >> 5;
            int x = limit(32768 + vx + below(&r, 513) - 256, 0, 65280) / 256;
            int y = limit(32768 + vy + below(&r, 513) - 256, 0, 65280) / 256;
            float ox, oy;
            ready_stick_process(stick, (float)x, (float)y, &ox, &oy);
            if (i % stride) continue;
            own = memory;
            expect_float(ox, "circle x");
            expect_float(oy, "circle y");
            own = false;
        }
        ready_stick_capture_snapshot(stick, &snapshot);
        expect_float(snapshot.circularity_sectors, "sector coverage");
        expect_float(snapshot.circularity, "degree coverage");
        expect_float(snapshot.max_radius, "radius");
        bool enough = golden_int();
        if (!enough) {
            CHECK(!ready_stick_capture_finish(stick, NULL));
        } else if (++done == 1 + id % 3) {
            CHECK(ready_stick_capture_finish(stick, NULL));
            break;
        }
    }
    expect_state(stick);

    if (id % 3 == 0) {
        play(stick, &m, &r, samples, false);
        return;
    }
    ready_stick_capture_begin(stick, READY_CAPTURE_FLICK);
    int speed = 6 + below(&r, 20), back = 6 + below(&r, 20);
    for (int cycle = 0; cycle < 60 + below(&r, 60); cycle++) {
        int tx = below(&r, 256) - 128, ty = below(&r, 256) - 128;
        if (below(&r, 2) == 0) tx = tx < 0 ? -128 : 127;
        else ty = ty < 0 ? -128 : 127;
        for (int i = 1; i <= speed; i++) feed(stick, 128 + tx * i / speed, 128 + ty * i / speed);
        for (int i = back - 1; i >= 0; i--) feed(stick, 128 + tx * i / back, 128 + ty * i / back);
    }
    /* The flick tables are measured by Ready's own stage: the mapper's numbers are read past.
     * Whether it had enough flicks decides how much of the fixture follows. */
    own = true;
    ready_stick_capture_snapshot(stick, &snapshot);
    expect_int(snapshot.outbound_samples, "outbound samples");
    expect_int(snapshot.inbound_samples, "inbound samples");
    expect_float(snapshot.peak_magnitude, "peak");
    expect_float(snapshot.magnitude_coverage, "magnitude coverage");
    expect_float(snapshot.angular_coverage, "angular coverage");
    expect_ints(snapshot.outbound_counts, READY_STICK_GAIN_BINS, "outbound counts");
    expect_ints(snapshot.inbound_counts, READY_STICK_GAIN_BINS, "inbound counts");
    expect_ints(snapshot.angular_outbound_counts, READY_STICK_SECTORS, "angular outbound counts");
    expect_ints(snapshot.angular_inbound_counts, READY_STICK_SECTORS, "angular inbound counts");

    ready_flick_result flick;
    ready_stick_capture_finish(stick, &flick);
    bool mapper_finished = golden_int();
    if (mapper_finished) {
        expect_int(flick.applied, "applied");
        expect_int(flick.outbound_samples, "outbound samples");
        expect_int(flick.inbound_samples, "inbound samples");
        expect_float(flick.mismatch_before, "mismatch before");
        expect_float(flick.mismatch_after, "mismatch after");
        expect_float(flick.quality, "quality");
        expect_state(stick);
        play(stick, &m, &r, samples, false);
    }
    own = false;
}

static void compare_golden(ready_stick *stick, const char *path) {
    char name[32];
    golden = fopen(path, "r");
    if (!golden) {
        printf("FAIL cannot open %s\n", path);
        exit(1);
    }
    CHECK(!strcmp(token(), "ready-stick-golden"));
    CHECK(golden_int() == 1);
    int cases = golden_int(), step = golden_int(), samples = golden_int(), wizards = golden_int();
    stride = golden_int();
    scope = name;
    for (int i = 0; i < cases; i++) {
        snprintf(name, sizeof name, "case %d", i * step);
        compare_processing(stick, i * step, samples);
    }
    for (int i = 0; i < wizards; i++) {
        snprintf(name, sizeof name, "wizard %d", i);
        compare_wizard(stick, i, samples);
    }
    char rest[2];
    CHECK(fscanf(golden, "%1s", rest) == EOF);
    fclose(golden);
    scope = "";
    printf("golden: %d cases, %d wizards, %ld floats compared with the mapper, %ld not bit-identical, largest error %.3g; %ld values of the stages with memory not compared\n",
           cases, wizards, compared, different, worst, skipped);
}

/* Promises of this API ---------------------------------------------------------------------- */

static void test_contract(ready_stick *stick) {
    ready_stick_settings before, after, s;
    ready_capture_snapshot snapshot;
    ready_flick_result flick;
    float x, y;
    scope = "contract";

    /* Cancel gives back exactly what there was, whatever the step. */
    rng r = rng_make(7);
    ready_stick_settings_default(&s);
    random_options(&s, 0x7ff, &r);
    do random_calibration(&s, &r); while (!s.circularity_calibrated || !s.bidirectional_calibrated);
    s.auto_calibrate = false;
    ready_stick_init(stick);
    ready_stick_apply(stick, &s);
    ready_stick_export(stick, &before);
    motion m = { .x = 32768, .y = 32768, .len = 1 };
    for (int step = READY_CAPTURE_CENTER; step <= READY_CAPTURE_FLICK; step++) {
        ready_stick_capture_begin(stick, (ready_capture_step)step);
        for (int i = 0; i < 500; i++) {
            motion_step(&m, &r);
            feed(stick, m.x / 256, m.y / 256);
        }
        ready_stick_export(stick, &after);
        CHECK(!memcmp(&before, &after, sizeof before));
        ready_stick_capture_cancel(stick);
        ready_stick_export(stick, &after);
        CHECK(!memcmp(&before, &after, sizeof before));
        ready_stick_capture_snapshot(stick, &snapshot);
        CHECK(snapshot.step == READY_CAPTURE_IDLE);
    }
    CHECK(!ready_stick_take_dirty(stick));

    /* Too few flicks: refused, and the old tables stay. (How they are counted is checked below
     * with a plain profile: this one has a dead zone of 0.86, behind which a flick is a jump.) */
    ready_stick_capture_begin(stick, READY_CAPTURE_FLICK);
    for (int cycle = 0; cycle < 3; cycle++) {
        for (int i = 0; i <= 20; i++) feed(stick, 128 + 6 * i, 128);
        for (int i = 20; i >= 0; i--) feed(stick, 128 + 6 * i, 128);
    }
    CHECK(!ready_stick_capture_finish(stick, &flick) && !flick.applied);
    ready_stick_capture_cancel(stick);
    ready_stick_export(stick, &after);
    CHECK(!memcmp(&before, &after, sizeof before));

    /* A flick step wants 240 ms of flick each way, the turns left out: eight flicks of 40 ms
     * out and 40 ms back are not enough, fourteen are. */
    ready_stick_init(stick);
    ready_stick_capture_begin(stick, READY_CAPTURE_FLICK);
    for (int cycle = 0; cycle < 14; cycle++) {
        if (cycle == 8) {
            CHECK(!ready_stick_capture_finish(stick, &flick) && flick.outbound_samples >= 30 && flick.outbound_samples < 60 &&
                  flick.inbound_samples >= 30 && flick.inbound_samples < 60);
            ready_stick_capture_snapshot(stick, &snapshot);
            CHECK(snapshot.step == READY_CAPTURE_FLICK);
        }
        for (int i = 1; i <= 10; i++) feed(stick, 128 + 12 * i, 128);
        for (int i = 9; i >= 0; i--) feed(stick, 128 + 12 * i, 128);
    }
    CHECK(ready_stick_capture_finish(stick, &flick) && flick.applied && ready_stick_take_dirty(stick));

    /* A centre needs 40 samples of a stick that rests. */
    ready_stick_capture_begin(stick, READY_CAPTURE_CENTER);
    for (int i = 0; i < 39; i++) feed(stick, 130, 127);
    CHECK(!ready_stick_capture_center_session(stick));
    for (int i = 0; i < 40; i++) feed(stick, 130, 127);
    CHECK(ready_stick_capture_center_session(stick));
    for (int i = 0; i < 96; i++) feed(stick, 125 + i % 11, 127);
    CHECK(!ready_stick_capture_center_session(stick));
    ready_stick_capture_cancel(stick);
    ready_stick_apply(stick, &before);

    /* A setting changed during a capture survives it. */
    ready_stick_capture_begin(stick, READY_CAPTURE_CENTER);
    after.deadzone = 0.25f;
    ready_stick_apply(stick, &after);
    for (int session = 0; session < 6; session++) {
        for (int i = 0; i < 100; i++) feed(stick, 131, 124);
        CHECK(ready_stick_capture_center_session(stick));
    }
    CHECK(ready_stick_capture_finish(stick, NULL));
    CHECK(ready_stick_take_dirty(stick));
    ready_stick_export(stick, &s);
    CHECK(s.deadzone == 0.25f && s.center_x == 131.0f && s.center_y == 124.0f);
    CHECK(!memcmp(s.map, before.map, sizeof s.map));
    ready_stick_process(stick, 131.0f, 124.0f, &x, &y);
    CHECK(!ready_stick_capture_center_session(stick));
    CHECK(!ready_stick_capture_finish(stick, NULL));

    /* Applying what was exported changes nothing, nor does normalizing first. */
    ready_stick_apply(stick, &s);
    ready_stick_export(stick, &after);
    CHECK(!memcmp(&s, &after, sizeof s));
    ready_stick_settings_normalize(&after);
    CHECK(!memcmp(&s, &after, sizeof s));

    /* Broken numbers become defaults, broken samples a neutral stick. */
    ready_stick_settings_default(&s);
    s.center_x = s.deadzone = s.sensitivity = s.radial_gain = s.angle_snapping = s.smoothing_factor = NAN;
    s.center_y = s.outer_deadzone = s.backlash = INFINITY;
    s.min_x = -2000000000;
    s.max_x = 2000000000;
    s.map[7] = NAN;
    s.circularity_calibrated = true;
    s.outbound[3] = INFINITY;
    s.mode = (ready_deadzone_mode)99;
    s.curve = (ready_curve)-1;
    ready_stick_settings_normalize(&s);
    CHECK(s.center_x == 128.0f && s.center_y == 128.0f && s.deadzone == 0.1f && s.sensitivity == 1.0f && s.radial_gain == 1.0f);
    CHECK(s.angle_snapping == 0.0f && s.smoothing_factor == 0.5f && s.outer_deadzone == 0.0f && s.backlash == 0.0f);
    CHECK(s.min_x == 0 && s.max_x == 255 && s.map[7] == 0.0f && !s.circularity_calibrated && s.outbound[3] == 0.0f);
    CHECK(s.mode == READY_DEADZONE_NONE && s.curve == READY_CURVE_LINEAR);
    ready_stick_init(stick);
    const float broken[] = { NAN, INFINITY, -INFINITY };
    for (int i = 0; i < 3; i++) {
        ready_stick_process(stick, broken[i], 128.0f, &x, &y);
        CHECK(x == 0.0f && y == 0.0f);
    }

    /* Just above the positive x axis the angle rounds to 360: no read past the map. */
    ready_stick_settings_default(&s);
    s.deadzone = 0.0f;
    s.center_y = 128.00001f;
    ready_stick_apply(stick, &s);
    ready_stick_process(stick, 255.0f, 128.0f, &x, &y);
    CHECK(x > 0.99f && x <= 1.0f && fabsf(y) < 0.001f);

    /* Directions and limits with default settings. */
    ready_stick_init(stick);
    ready_stick_process(stick, 128.0f, 0.0f, &x, &y);
    CHECK(y == 1.0f && fabsf(x) < 1e-6f);
    ready_stick_process(stick, 132.0f, 130.0f, &x, &y);
    CHECK(x == 0.0f && y == 0.0f);
    scope = "";
}

/* Benchmark ------------------------------------------------------------------------------------ */

static void benchmark(ready_stick *stick, const char *name, const ready_stick_settings *settings, double limit) {
    enum { POINTS = 4096, ROUNDS = 1000 };
    static float xs[POINTS], ys[POINTS];
    rng r = rng_make(42);
    motion m = { .x = 32768, .y = 32768, .len = 1 };
    for (int i = 0; i < POINTS; i++) {
        motion_step(&m, &r);
        xs[i] = (float)m.x / 256.0f;
        ys[i] = (float)m.y / 256.0f;
    }
    ready_stick_init(stick);
    ready_stick_apply(stick, settings);
    volatile float sink = 0.0f;
    uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    for (int round = 0; round < ROUNDS; round++) {
        float x, y, sum = 0.0f;
        for (int i = 0; i < POINTS; i++) {
            ready_stick_process(stick, xs[i], ys[i], &x, &y);
            sum += x + y;
        }
        sink += sum;
    }
    double ns = (double)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start) / ((double)POINTS * ROUNDS);
    printf("benchmark: %-14s %6.1f ns per stick sample\n", name, ns);
    /* Without memory a sample costs tens of nanoseconds. With every stage on, a 4 ms sample
     * is followed in eight steps: about a microsecond, the same work per second at any rate. */
    CHECK(ns < limit);
}

/* Time: any rate, no drift, no jump ----------------------------------------------------- */

static double ease(double a, double b, double t) { t = t < a ? 0 : t > b ? 1 : (t - a) / (b - a); return t * t * (3 - 2 * t); }

/* A thumb, as a function of time in seconds: slow arc, rest, flick out in 60 ms, slower
 * way back, small wobble. Continuous, as a real stick. Raw units, y down. */
static void movement(double t, double *x, double *y) {
    double phase = fmod(t, 2.0), angle = t * 2.3, radius;
    if (phase < 0.6) radius = 0.95 * sin(phase / 0.6 * 3.14159265);
    else if (phase < 0.8) radius = 0.0;
    else if (phase < 1.0) radius = ease(0.80, 0.86, phase);
    else if (phase < 1.4) radius = 1.0 - ease(1.0, 1.4, phase) * 0.8;
    else radius = 0.2 + 0.1 * sin((phase - 1.4) * 9.0) * (1.0 - ease(1.85, 2.0, phase)) - 0.2 * ease(1.8, 2.0, phase);
    *x = 128.0 + 120.0 * radius * cos(angle);
    *y = 128.0 - 120.0 * radius * sin(angle);
}

#define TRACE_STEP  0.008        /* every rate below has a sample there */
#define TRACE_COUNT 750          /* six seconds */
typedef struct { float x[TRACE_COUNT], y[TRACE_COUNT]; } trace;

/* The movement sampled at `rate` reports a second (0: between 0.4 and 2.4 ms apart, at
 * random), the output kept every 8 ms. */
static void run_rate(const ready_stick_settings *s, int rate, trace *out) {
    ready_stick *stick = malloc(ready_stick_size());
    ready_stick_init(stick);
    ready_stick_apply(stick, s);
    rng r = rng_make(5);
    double t = 0, last = 0;
    for (int k = 0; k < TRACE_COUNT;) {
        double mark = (k + 1) * TRACE_STEP;
        double next = rate ? t + 1.0 / rate : t + 0.0004 + 0.002 * unit(&r);
        if (next > mark - 1e-9) next = mark;
        t = next;
        double rx, ry;
        float x, y;
        movement(t, &rx, &ry);
        ready_stick_set_interval(stick, (float)((t - last) * 1e6));
        last = t;
        ready_stick_process(stick, (float)rx, (float)ry, &x, &y);
        if (t >= mark - 1e-9) { out->x[k] = x; out->y[k] = y; k++; }
    }
    free(stick);
}

static void compare_traces(const trace *a, const trace *b, float *mean, float *largest) {
    double sum = 0;
    *largest = 0.0f;
    for (int k = 25; k < TRACE_COUNT; k++) {
        float d = hypotf(a->x[k] - b->x[k], a->y[k] - b->y[k]);
        sum += d;
        if (d > *largest) *largest = d;
    }
    *mean = (float)(sum / (TRACE_COUNT - 25));
}

/* The same movement at every rate: the outputs agree at every common instant. What is left
 * is what a slower pad does not know: where the stick was between two reports, and so the
 * instant a flick stopped, to one report interval. Limits for 250 Hz and faster (also for
 * reports unevenly apart), and for 125 Hz. */
static void same_at_any_rate(const char *name, const ready_stick_settings *s, float mean, float largest, float slow_mean, float slow_largest) {
    static const int rates[] = { 125, 250, 500, 1000, 2000, 0 };
    static trace reference, other;
    run_rate(s, 8000, &reference);
    printf("rates: %-20s against 8 kHz, mean / largest:", name);
    for (unsigned i = 0; i < sizeof rates / sizeof *rates; i++) {
        float m, l;
        run_rate(s, rates[i], &other);
        compare_traces(&reference, &other, &m, &l);
        if (rates[i]) printf("  %d Hz %.5f / %.4f", rates[i], m, l);
        else printf("  uneven %.5f / %.4f", m, l);
        CHECK(m <= (rates[i] == 125 ? slow_mean : mean));
        CHECK(l <= (rates[i] == 125 ? slow_largest : largest));
    }
    printf("\n");
}

static void uneven_tables(ready_stick_settings *s) {
    s->bidirectional = s->bidirectional_calibrated = true;
    for (int i = 0; i < READY_STICK_GAIN_BINS; i++) { s->outbound[i] = 0.7f; s->inbound[i] = 1.6f; }
}

/* What a stick sends while the thumb holds it: `kind` 0 nothing, 1 the flicker of an 8 bit
 * value between two steps, 2 noise of a finer sensor. Raw units. */
static float tremor(rng *r, int kind) {
    if (kind == 1) return below(r, 3) == 0 ? 1.0f : 0.0f;
    if (kind == 2) return (float)below(r, 2001) / 1000.0f - 1.0f;
    return 0.0f;
}

/* Held on a circle, or still, with tremor: the output stays where the stick is. Returns the
 * largest distance between the output and the output of a stick without memory. */
static float held(const ready_stick_settings *s, int rate, int kind, bool circle, float *mean_radius) {
    ready_stick *stick = malloc(ready_stick_size()), *plain = malloc(ready_stick_size());
    ready_stick_settings none = *s;
    none.bidirectional = none.bidirectional_angular = none.smoothing = none.angular_filter = false;
    none.return_aggressiveness = 0.0f;
    ready_stick_init(stick);
    ready_stick_init(plain);
    ready_stick_apply(stick, s);
    ready_stick_apply(plain, &none);
    rng r = rng_make(11);
    const double step = 1.0 / rate;
    float largest = 0.0f;
    double sum = 0;
    int count = 0;
    for (double t = step; t <= 8.0; t += step) {
        double angle = circle ? t * 1.7 : 0.6;
        /* First a flick out and back, so that there is something to forget. */
        double radius = t < 0.3 ? 108.0 * ease(0.0, 0.08, t) * (1.0 - 0.6 * ease(0.1, 0.3, t)) + 43.2 * ease(0.1, 0.3, t) * 0 : 0;
        radius = t < 0.3 ? 108.0 * (ease(0.0, 0.08, t) - 0.5 * ease(0.1, 0.3, t)) : 54.0 + 54.0 * ease(0.3, 0.5, t);
        float rx = (float)(128.0 + radius * cos(angle)) + tremor(&r, kind), ry = (float)(128.0 - radius * sin(angle)) + tremor(&r, kind);
        if (kind == 1) { rx = floorf(rx); ry = floorf(ry); }
        float x, y, px, py;
        ready_stick_set_interval(stick, (float)(step * 1e6));
        ready_stick_process(stick, rx, ry, &x, &y);
        ready_stick_process(plain, rx, ry, &px, &py);
        if (t < 1.5) continue;        /* resting on the circle since 0.5 s */
        float d = hypotf(x - px, y - py);
        if (d > largest) largest = d;
        sum += hypotf(x, y);
        count++;
    }
    if (mean_radius) *mean_radius = (float)(sum / count);
    free(stick);
    free(plain);
    return largest;
}

/* Flick tables, centre window and sample counts from the same gestures at any rate. */
static void capture_rates(int interval, ready_flick_result *flick, ready_stick_settings *result, bool *short_rest, bool *long_rest) {
    ready_stick *stick = malloc(ready_stick_size());
    ready_stick_init(stick);
    ready_stick_settings s;
    ready_stick_settings_default(&s);
    ready_stick_apply(stick, &s);
    ready_stick_set_interval(stick, (float)interval);
    float x, y;
    /* Centre: 120 ms of rest is too short, 200 ms is enough (160 ms are wanted). */
    ready_stick_capture_begin(stick, READY_CAPTURE_CENTER);
    for (int us = interval; us <= 120000; us += interval) ready_stick_process(stick, 129.0f, 127.0f, &x, &y);
    *short_rest = ready_stick_capture_center_session(stick);
    for (int us = interval; us <= 200000; us += interval) ready_stick_process(stick, 129.0f, 127.0f, &x, &y);
    *long_rest = ready_stick_capture_center_session(stick);
    ready_stick_capture_cancel(stick);
    /* Flicks out in 90 ms and back in 220 ms, in many directions. */
    ready_stick_capture_begin(stick, READY_CAPTURE_FLICK);
    for (int round = 0; round < 96; round++) {
        double angle = round * 0.37;
        for (int us = interval; us <= 400000; us += interval) {
            double t = us / 1e6, radius = t < 0.09 ? t / 0.09 : t < 0.31 ? 1.0 - (t - 0.09) / 0.22 : 0.0;
            radius *= 0.97;
            ready_stick_process(stick, (float)(128.0 + 120.0 * radius * cos(angle)), (float)(128.0 - 120.0 * radius * sin(angle)), &x, &y);
        }
    }
    ready_stick_capture_finish(stick, flick);
    ready_stick_export(stick, result);
    free(stick);
}

static void test_time(void) {
    scope = "time";
    ready_stick_settings s;

    /* 1. The same at any rate. */
    ready_stick_settings_default(&s);
    same_at_any_rate("nothing with memory", &s, 0.0f, 0.0f, 0.0f, 0.0f);
    ready_stick_settings_default(&s);
    uneven_tables(&s);
    same_at_any_rate("bidirectional", &s, 0.0005f, 0.025f, 0.002f, 0.07f);
    ready_stick_settings_default(&s);
    s.return_aggressiveness = 0.5f;
    same_at_any_rate("return", &s, 0.0001f, 0.003f, 0.0001f, 0.003f);
    ready_stick_settings_default(&s);
    s.angular_filter = true;
    s.angular_filter_strength = 0.6f;
    same_at_any_rate("angular filter", &s, 0.0003f, 0.001f, 0.0003f, 0.0015f);
    ready_stick_settings_default(&s);
    s.smoothing = true;
    s.smoothing_factor = 0.5f;
    same_at_any_rate("smoothing", &s, 0.0003f, 0.006f, 0.0005f, 0.015f);
    uneven_tables(&s);
    s.return_aggressiveness = -0.5f;
    s.angular_filter = true;
    s.backlash = 0.05f;
    same_at_any_rate("everything", &s, 0.0008f, 0.02f, 0.0025f, 0.08f);

    /* 2. Precise: a stick that is held gives its position, whatever it did before and
     * however it trembles. */
    ready_stick_settings_default(&s);
    s.deadzone = 0.0f;
    uneven_tables(&s);
    s.return_aggressiveness = 0.5f;
    s.angular_filter = true;
    s.smoothing = true;
    static const int rates[] = { 250, 1000, 8000 };
    for (unsigned i = 0; i < 3; i++) {
        float still = held(&s, rates[i], 0, false, NULL);
        printf("held: %4d Hz, still, no tremor: at most %.6f from the stick\n", rates[i], still);
        CHECK(still <= 1e-5f);
    }
    ready_stick_settings_default(&s);
    s.deadzone = 0.0f;
    uneven_tables(&s);
    for (int kind = 1; kind <= 2; kind++) {
        float radius[3], away[3];
        for (unsigned i = 0; i < 3; i++) away[i] = held(&s, rates[i], kind, true, &radius[i]);
        ready_stick_settings plain = s;
        plain.bidirectional = false;
        float measured;
        held(&plain, 1000, kind, true, &measured);
        printf("held: on a circle, %s: radius %.4f measured; %.4f %.4f %.4f at 250, 1000 and 8000 Hz; at most %.4f %.4f %.4f away\n",
               kind == 1 ? "8 bit flicker" : "sensor noise", measured, radius[0], radius[1], radius[2], away[0], away[1], away[2]);
        for (unsigned i = 0; i < 3; i++) {
            CHECK(fabsf(radius[i] - measured) < 0.003f);   /* nothing walks away */
            CHECK(away[i] < 0.02f);                        /* never further than the tremor itself */
        }
    }

    {   /* A slow pad with a noisy stick, 125 Hz. */
        float radius, measured, away = held(&s, 125, 2, true, &radius);
        ready_stick_settings plain = s;
        plain.bidirectional = false;
        held(&plain, 125, 2, true, &measured);
        printf("held: on a circle, sensor noise, 125 Hz: radius %.4f measured, %.4f; at most %.4f away\n", measured, radius, away);
        CHECK(fabsf(radius - measured) < 0.003f && away < 0.02f);
    }

    /* Anything at all: numbers that are not numbers, reports a quarter of a second or a
     * tenth of a millisecond apart, every option. The output stays a point of the disc. */
    {
        rng r = rng_make(23);
        ready_stick *stick = malloc(ready_stick_size());
        ready_stick_init(stick);
        int outside = 0;
        for (int round = 0; round < 400; round++) {
            ready_stick_settings any;
            ready_stick_settings_default(&any);
            random_options(&any, below(&r, 2048), &r);
            random_calibration(&any, &r);
            ready_stick_apply(stick, &any);
            for (int i = 0; i < 500; i++) {
                int kind = below(&r, 40);
                float rx = kind == 0 ? NAN : kind == 1 ? INFINITY : (float)below(&r, 2560) / 10.0f;
                float ry = kind == 2 ? -INFINITY : (float)below(&r, 2560) / 10.0f, x, y;
                int gap = below(&r, 6);
                ready_stick_set_interval(stick, gap == 0 ? 100.0f : gap == 1 ? 250000.0f : gap == 2 ? NAN : (float)(100 + below(&r, 20000)));
                ready_stick_process(stick, rx, ry, &x, &y);
                if (!isfinite(x) || !isfinite(y) || hypotf(x, y) > 1.0001f) outside++;
            }
        }
        printf("anything: 200000 samples of every kind, %d outputs outside the disc\n", outside);
        CHECK(outside == 0);
        free(stick);
    }

    /* 3. No jump: a stick let go returns without the output going back and forth. */
    ready_stick_settings_default(&s);
    s.deadzone = 0.0f;
    s.return_aggressiveness = 0.5f;
    for (unsigned i = 0; i < 3; i++) {
        ready_stick *stick = malloc(ready_stick_size());
        ready_stick_init(stick);
        ready_stick_apply(stick, &s);
        const double step = 1.0 / rates[i];
        float previous = 0.0f, largest_rise = 0.0f, largest_fall = 0.0f;
        for (double t = step; t <= 0.6; t += step) {
            /* held at 0.8, then back to the centre in 200 ms */
            double radius = t < 0.2 ? 0.8 : t < 0.4 ? 0.8 * (1.0 - ease(0.2, 0.4, t)) : 0.0;
            float x, y;
            ready_stick_set_interval(stick, (float)(step * 1e6));
            ready_stick_process(stick, (float)(128.0 + 120.0 * radius), 128.0f, &x, &y);
            if (t > 0.2) {
                if (x - previous > largest_rise) largest_rise = x - previous;
                if ((previous - x) / (float)step > largest_fall) largest_fall = (previous - x) / (float)step;
            }
            previous = x;
        }
        printf("return: %4d Hz, a stick let go never goes back up (%.6f) and falls at %.1f a second at most\n",
               rates[i], largest_rise, largest_fall);
        CHECK(largest_rise <= 1e-6f);
        CHECK(largest_fall < 40.0f);
        free(stick);
    }

    /* 4. The wizard measures the same at any rate. */
    ready_flick_result flick[3];
    ready_stick_settings result[3];
    bool short_rest[3], long_rest[3];
    static const int intervals[] = { 4000, 1000, 125 };
    for (int i = 0; i < 3; i++) capture_rates(intervals[i], &flick[i], &result[i], &short_rest[i], &long_rest[i]);
    float table = 0.0f;
    for (int rate = 1; rate < 3; rate++)
        for (int i = 0; i < READY_STICK_GAIN_BINS; i++) {
            table = fmaxf(table, fabsf(result[0].outbound[i] - result[rate].outbound[i]));
            table = fmaxf(table, fabsf(result[0].inbound[i] - result[rate].inbound[i]));
        }
    printf("wizard: flick samples %d/%d at 250 Hz, %d/%d at 1000 Hz, %d/%d at 8 kHz; tables differ by %.4f at most\n",
           flick[0].outbound_samples, flick[0].inbound_samples, flick[1].outbound_samples, flick[1].inbound_samples,
           flick[2].outbound_samples, flick[2].inbound_samples, table);
    for (int i = 0; i < 3; i++) {
        CHECK(flick[i].applied);
        /* A turn is found within one report: 4 ms a stroke at 250 Hz. */
        CHECK(abs(flick[i].outbound_samples - flick[0].outbound_samples) <= flick[0].outbound_samples / 12);
        CHECK(abs(flick[i].inbound_samples - flick[0].inbound_samples) <= flick[0].inbound_samples / 12);
        CHECK(!short_rest[i] && long_rest[i]);
    }
    CHECK(table < 0.01f);
    /* Out at 10.8 a second, back at 4.4: the tables say so (0.9 of the way, the default strength). */
    CHECK(fabsf(result[1].outbound[30] - (1.0f + (7.6f / 10.78f - 1.0f) * 0.9f)) < 0.02f);
    scope = "";
}

int main(int argc, char **argv) {
    char path[1024];
    if (argc > 1) {
        snprintf(path, sizeof path, "%s", argv[1]);
    } else {
        const char *slash = strrchr(__FILE__, '/');
        snprintf(path, sizeof path, "%.*sstick_golden.txt", slash ? (int)(slash - __FILE__ + 1) : 0, __FILE__);
    }
    ready_stick *stick = malloc(ready_stick_size());
    if (!stick) return 1;
    compare_golden(stick, path);
    test_contract(stick);
    test_time();

    ready_stick_settings s;
    ready_stick_settings_default(&s);
    benchmark(stick, "default", &s, 200.0);
    rng r = rng_make(3);
    random_options(&s, 0x7f6, &r);
    do random_calibration(&s, &r); while (!s.circularity_calibrated || !s.bidirectional_calibrated || !s.bidirectional_angular_calibrated);
    s.auto_calibrate = true;
    s.angle_snapping = 5.0f;
    s.return_aggressiveness = 0.5f;
    s.backlash = 0.05f;
    s.anti_deadzone = 0.1f;
    s.radial_gain = 1.5f;
    benchmark(stick, "everything on", &s, 3000.0);

    free(stick);
    printf("%s: %d checks, %d failures\n", failures ? "FAILED" : "passed", checks, failures);
    return failures != 0;
}
