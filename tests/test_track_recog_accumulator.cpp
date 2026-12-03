#include "match_engine.h"
#include "resident_db.h"
#include "track_recog_accumulator.h"

#include <cmath>
#include <cstdio>
#include <vector>

namespace {

int g_pass = 0;
int g_fail = 0;

void check(bool cond, const char* msg) {
    if (cond) {
        ++g_pass;
    } else {
        ++g_fail;
        std::fprintf(stderr, "FAIL: %s\n", msg);
    }
}

std::vector<float> norm4(float a, float b, float c, float d) {
    const float n = std::sqrt(a * a + b * b + c * c + d * d);
    return {a / n, b / n, c / n, d / n};
}

EmbeddingRow make_row(int64_t id, int64_t rid, const char* src, std::vector<float> vec) {
    EmbeddingRow r;
    r.id          = id;
    r.resident_id = rid;
    r.source      = src;
    r.vector      = std::move(vec);
    return r;
}

} // namespace

int main() {
    MatchEngine engine;
    engine.build({make_row(1, 10, "id_photo", norm4(1.0f, 0.0f, 0.0f, 0.0f)),
                  make_row(2, 20, "id_photo", norm4(0.0f, 1.0f, 0.0f, 0.0f))},
                 4);

    TrackRecogConfig cfg;
    cfg.min_confirm_hits        = 2;
    cfg.match_margin            = 0.06f;
    cfg.margin_bypass_bonus     = 0.12f;
    cfg.strong_single_thr_bonus = 0.14f;
    cfg.min_sample_interval_ms  = 150.0;
    cfg.tentative_retry_ms      = 180.0;

    TrackRecogAccumulator acc(cfg);
    const float           thr = 0.40f;

    // 1. Single noisy frame above threshold must NOT latch immediately (tentative = true).
    {
        int  n   = 0;
        auto q1  = norm4(0.50f, 0.0f, 0.866f, 0.0f); // cos(res 10) = 0.50, margin = 0.50
        auto f1  = acc.add_and_fuse(1, q1, 0.80f, true, 1000.0, n);
        auto t2  = engine.match_top2(f1, -1.0f);
        auto dec = acc.evaluate_and_record(1, t2, thr, n, 1000.0);
        check(n == 1, "first accepted sample recorded");
        check(dec.resident_id == 10, "candidate resident detected");
        check(!dec.should_latch && dec.tentative && dec.confirm_hits == 1,
              "1st hit is tentative and does not latch");
        check(!acc.wants_fast_retry(1, 1100.0), "fast retry respects tentative_retry_ms");
        check(acc.wants_fast_retry(1, 1200.0), "fast retry triggers after tentative_retry_ms");

        // 2nd consistent frame -> fuses & latches!
        auto q2   = norm4(0.52f, 0.0f, -0.854f, 0.0f); // opposite noise averages out!
        auto f2   = acc.add_and_fuse(1, q2, 0.85f, true, 1200.0, n);
        auto t2_2 = engine.match_top2(f2, -1.0f);
        auto dec2 = acc.evaluate_and_record(1, t2_2, thr, n, 1200.0);
        check(n == 2, "second sample accumulated after interval");
        check(t2_2.best.similarity > 0.90f,
              "multi-frame fusion cancels orthogonal noise and boosts cosine");
        check(dec2.should_latch && !dec2.tentative && dec2.confirm_hits == 2,
              "2nd consistent hit latches track");
    }

    // 2. Single-frame fluke followed by non-match resets tentative state (no false latch).
    {
        int  n   = 0;
        auto q1  = norm4(0.45f, 0.0f, 0.893f, 0.0f);
        auto f1  = acc.add_and_fuse(2, q1, 0.70f, true, 2000.0, n);
        auto d1  = acc.evaluate_and_record(2, engine.match_top2(f1, -1.0f), thr, n, 2000.0);
        check(d1.tentative && !d1.should_latch, "fluke frame stays tentative");

        auto q2 = norm4(0.0f, 0.0f, 0.0f, 1.0f); // stranger vector
        auto f2 = acc.add_and_fuse(2, q2, 0.90f, true, 2200.0, n);
        auto d2 = acc.evaluate_and_record(2, engine.match_top2(f2, -1.0f), thr, n, 2200.0);
        check(!d2.should_latch && !d2.tentative && d2.resident_id == -1,
              "stranger 2nd frame drops fused cosine below threshold and clears tentative");
        check(!acc.wants_fast_retry(2, 2500.0), "no fast retry after non-match");
    }

    // 3. Runner-up margin gate rejects ambiguous face near both resident 10 and 20.
    {
        int  n   = 0;
        auto q   = norm4(0.46f, 0.43f, 0.777f, 0.0f); // cos10=0.46, cos20=0.43 -> margin=0.03 < 0.06
        auto f   = acc.add_and_fuse(3, q, 0.85f, true, 3000.0, n);
        auto dec = acc.evaluate_and_record(3, engine.match_top2(f, -1.0f), thr, n, 3000.0);
        check(dec.margin_rejected && dec.resident_id == -1 && !dec.should_latch,
              "runner-up margin gate rejects ambiguous match");
    }

    // 4. Blurry (accepted=false) frame does not pollute stored clean sample.
    {
        int  n      = 0;
        auto clean  = norm4(0.80f, 0.0f, 0.60f, 0.0f);
        auto f1     = acc.add_and_fuse(4, clean, 0.90f, true, 4000.0, n);
        auto blurry = norm4(0.0f, 0.0f, 0.0f, 1.0f);
        auto f2     = acc.add_and_fuse(4, blurry, 0.10f, false, 4200.0, n);
        check(n == 1, "blurry frame ignored by sample buffer");
        check(std::fabs(f2[0] - f1[0]) < 1e-5f,
              "blurry frame falls back to existing clean fused vector");
    }

    // 5. Reset & prune_inactive clean up state.
    acc.reset_track(1);
    acc.prune_inactive({4});
    check(acc.tracked_count() == 1, "prune_inactive keeps only active tracks");

    std::printf("test_track_recog_accumulator: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
