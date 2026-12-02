#include <cmath>
#include <cstdio>
#include <vector>

#include "match_engine.h"
#include "resident_db.h"
#include "resident_self_enroll.h"

namespace {

int g_checks = 0;
int g_fail   = 0;

#define CHECK(c, m)                                                                                \
    do {                                                                                           \
        ++g_checks;                                                                                \
        if (!(c)) {                                                                                \
            ++g_fail;                                                                              \
            std::printf("  FAIL: %s (line %d)\n", m, __LINE__);                                    \
        }                                                                                          \
    } while (0)

std::vector<float> norm4(float a, float b, float c, float d) {
    std::vector<float> v = {a, b, c, d};
    float              s = 0.0f;
    for (float x : v) s += x * x;
    s = std::sqrt(s);
    for (float& x : v) x /= s;
    return v;
}

EmbeddingRow make_row(int64_t id, int64_t rid, const char* src, std::vector<float> vec) {
    EmbeddingRow r;
    r.id             = id;
    r.resident_id    = rid;
    r.source         = src;
    r.declared_dim   = static_cast<int64_t>(vec.size());
    r.blob_nbytes    = r.declared_dim * static_cast<int64_t>(sizeof(float));
    r.metadata_valid = true;
    r.blob_valid     = true;
    r.vector         = std::move(vec);
    return r;
}

} // namespace

int main() {
    // Resident 1: trusted id_photo at (1,0,0,0) + cabin vector drifted to (0.6, 0.8, 0, 0).
    // Resident 2: trusted id_photo at (0, 0, 1, 0).
    MatchEngine engine;
    engine.build({make_row(1, 1, "id_photo", norm4(1.0f, 0.0f, 0.0f, 0.0f)),
                  make_row(2, 1, "cabin", norm4(0.6f, 0.8f, 0.0f, 0.0f)),
                  make_row(3, 2, "id_photo", norm4(0.0f, 0.0f, 1.0f, 0.0f))},
                 4);

    ResidentSelfEnroller enroller;
    const double         t0 = 100000.0;

    // 1. Drifted query matching cabin (cos ~0.99) but weak to id_photo (cos ~0.40) -> REJECTED!
    {
        auto q  = norm4(0.40f, 0.9165f, 0.0f, 0.0f);
        auto st = engine.evaluate_for_self_enroll(q);
        CHECK(st.best_resident_id == 1 && st.best_sim > 0.95f && st.best_trusted_sim < 0.45f,
              "match stats distinguish high cabin sim from weak trusted id_photo sim");
        CHECK(!enroller.try_accept(1, st, 0.90f, t0),
              "anti-drift anchor rejects sample that only matches old cabin embedding");
    }

    // 2. Ambiguous query near resident 2 (margin < 0.15) -> REJECTED!
    {
        auto q  = norm4(0.75f, 0.0f, 0.66f, 0.0f);
        auto st = engine.evaluate_for_self_enroll(q);
        CHECK(st.best_resident_id == 1 && (st.best_sim - st.runner_up_sim) < 0.15f,
              "runner-up margin computed accurately");
        CHECK(!enroller.try_accept(1, st, 0.90f, t0),
              "runner-up margin gate rejects ambiguous sample");
    }

    // 3. Near-duplicate of existing id_photo (max_own_sim >= 0.82) -> REJECTED by diversity gate!
    {
        auto q  = norm4(0.95f, 0.0f, 0.0f, 0.31f);
        auto st = engine.evaluate_for_self_enroll(q);
        CHECK(st.max_own_sim >= 0.82f, "near-duplicate has high max_own_sim");
        CHECK(!enroller.try_accept(1, st, 0.90f, t0),
              "diversity gate rejects near-duplicate sample");
    }

    // 4. Low quality (< 0.75) -> REJECTED!
    {
        auto q  = norm4(0.70f, 0.0f, 0.0f, 0.714f); // sim_trusted = 0.70, max_own = 0.70, margin = 0.70
        auto st = engine.evaluate_for_self_enroll(q);
        CHECK(!enroller.try_accept(1, st, 0.70f, t0),
              "quality gate rejects sample below 0.75");
    }

    // 5. Clean diverse sharp frontal sample -> ACCEPTED, then blocked for 6 hours!
    {
        auto q  = norm4(0.70f, 0.0f, 0.0f, 0.714f);
        auto st = engine.evaluate_for_self_enroll(q);
        CHECK(enroller.try_accept(1, st, 0.85f, t0),
              "clean diverse high-quality anchored sample is accepted");
        CHECK(!enroller.can_probe_resident(1, t0 + 1000.0),
              "resident enters 6-hour cooldown after acceptance");
        CHECK(!enroller.try_accept(1, st, 0.95f, t0 + 3600.0 * 1000.0),
              "second sample within 6 hours is rejected by cooldown");
        CHECK(enroller.can_probe_resident(1, t0 + 6.0 * 3600.0 * 1000.0 + 1.0),
              "resident becomes eligible again after 6-hour cooldown");
        CHECK(enroller.can_probe_resident(2, t0 + 1000.0),
              "other residents are unaffected by resident 1 cooldown");
    }

    // 6. Per-track probe spacing check.
    {
        CHECK(enroller.can_probe_track(42, 2, t0), "track 42 initially eligible for probe");
        enroller.mark_track_probed(42, t0);
        CHECK(!enroller.can_probe_track(42, 2, t0 + 200.0),
              "track 42 blocked within 500ms probe spacing");
        CHECK(enroller.can_probe_track(42, 2, t0 + 501.0),
              "track 42 eligible again after 500ms probe spacing");
    }

    std::printf("\n[test_resident_self_enroll] %d checks, %d failed\n", g_checks, g_fail);
    return g_fail == 0 ? 0 : 1;
}
