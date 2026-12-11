// Occupancy-guard + pet-alone thresholds come from a JSON file, not from code.
// Run from the repo root:  test_sos1_config [config/sos1_pet_alone.json]

#include "sos1_config.h"

#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>

namespace fs = std::filesystem;

static int checks = 0;
static int failed = 0;

#define CHECK(condition, message)                                                                  \
    do {                                                                                           \
        ++checks;                                                                                  \
        if (!(condition)) {                                                                        \
            ++failed;                                                                              \
            std::printf("  FAIL: %s (line %d)\n", message, __LINE__);                              \
        }                                                                                          \
    } while (0)

static std::string write_temp(const char* name, const std::string& body) {
    static const fs::path dir = fs::temp_directory_path() / ("sos1-config-" + std::to_string(getpid()));
    fs::create_directories(dir);
    const fs::path path = dir / name;
    std::ofstream(path) << body;
    return path.string();
}

static bool same(const Sos1Config& a, const Sos1Config& b) {
    return a.occupancy.max_count == b.occupancy.max_count &&
           a.occupancy.empty_reconcile_s == b.occupancy.empty_reconcile_s &&
           a.occupancy.empty_max_gap_ms == b.occupancy.empty_max_gap_ms &&
           a.occupancy.idle_person_interval_ms == b.occupancy.idle_person_interval_ms &&
           a.occupancy.require_known_door == b.occupancy.require_known_door &&
           a.pet.snapshot_crop_margin == b.pet.snapshot_crop_margin &&
           a.pet.snapshot_max_area_frac == b.pet.snapshot_max_area_frac &&
           a.pet.snapshot_max_crops == b.pet.snapshot_max_crops &&
           a.pet.enable == b.pet.enable && a.pet.alone_hold_s == b.pet.alone_hold_s &&
           a.pet.end_clear_s == b.pet.end_clear_s && a.pet.cooldown_s == b.pet.cooldown_s &&
           a.pet.animal_window_runs == b.pet.animal_window_runs &&
           a.pet.animal_window_min_hits == b.pet.animal_window_min_hits &&
           a.pet.animal_clear_s == b.pet.animal_clear_s &&
           a.pet.require_certain_count == b.pet.require_certain_count &&
           a.pet.event_queue_capacity == b.pet.event_queue_capacity;
}

int main(int argc, char** argv) {
    const std::string shipped = argc > 1 ? argv[1] : "config/sos1_pet_alone.json";
    std::string       error;

    // The proposed (not yet frozen) defaults from the Analyst/Research specs.
    const Sos1Config defaults;
    CHECK(defaults.occupancy.empty_reconcile_s == 20.0 &&
              defaults.occupancy.empty_max_gap_ms == 1500.0 &&
              defaults.occupancy.idle_person_interval_ms == 1000.0 &&
              defaults.occupancy.max_count == 14 && defaults.occupancy.require_known_door,
          "occupancy defaults follow the spec proposal");
    CHECK(defaults.pet.alone_hold_s == 10.0 && defaults.pet.end_clear_s == 5.0 &&
              defaults.pet.cooldown_s == 30.0 && defaults.pet.animal_window_runs == 5 &&
              defaults.pet.animal_window_min_hits == 3 && defaults.pet.animal_clear_s == 5.0 &&
              defaults.pet.event_queue_capacity == 32 && !defaults.pet.enable,
          "pet-alone defaults follow the spec proposal (disabled by default until enabled)");
    CHECK(defaults.pet.snapshot_crop_margin == 0.15 && defaults.pet.snapshot_max_area_frac == 0.25 &&
              defaults.pet.snapshot_max_crops == 4,
          "snapshot crop defaults: margin 0.15, at most 25% of the frame, 4 crops");
    CHECK(validate_sos1_config(defaults, error), "defaults validate");
    {
        // QA re-review P2: the shipped JSON must not drift on require_known_door either.
        Sos1Config drifted = defaults;
        drifted.occupancy.require_known_door = !defaults.occupancy.require_known_door;
        CHECK(!same(drifted, defaults), "the comparator notices require_known_door drift");
        Sos1Config margin = defaults;
        margin.pet.snapshot_crop_margin = 0.5;
        CHECK(!same(margin, defaults), "the comparator notices snapshot_crop_margin drift");
    }
    {
        Sos1Config m;
        CHECK(load_sos1_config(write_temp("margin.json", R"({"pet_alone":{"snapshot_crop_margin":0}})"), m,
                               error) && m.pet.snapshot_crop_margin == 0.0,
              "snapshot_crop_margin 0 (tight box) is accepted");
        Sos1Config untouched_area = defaults;
        CHECK(!load_sos1_config(write_temp("area_bad.json", R"({"pet_alone":{"snapshot_max_area_frac":0.9}})"),
                                untouched_area, error) && same(untouched_area, defaults),
              "QA round 3: a crop limit above half the frame is rejected (config cannot re-enable full frames)");
        CHECK(!load_sos1_config(write_temp("area_zero.json", R"({"pet_alone":{"snapshot_max_area_frac":0}})"),
                                untouched_area, error), "a zero area limit is rejected");
        CHECK(!load_sos1_config(write_temp("crops_bad.json", R"({"pet_alone":{"snapshot_max_crops":0}})"),
                                untouched_area, error), "snapshot_max_crops 0 is rejected");
        CHECK(!load_sos1_config(write_temp("crops_5.json", R"({"pet_alone":{"snapshot_max_crops":5}})"),
                                untouched_area, error) && same(untouched_area, defaults),
              "QA round 4: snapshot_max_crops 5 is rejected (hard ceiling 4)");
        CHECK(!load_sos1_config(write_temp("crops_16.json", R"({"pet_alone":{"snapshot_max_crops":16}})"),
                                untouched_area, error), "snapshot_max_crops 16 is rejected");
        Sos1Config four;
        CHECK(load_sos1_config(write_temp("crops_4.json", R"({"pet_alone":{"snapshot_max_crops":4}})"), four,
                               error) && four.pet.snapshot_max_crops == 4 && kSnapshotMaxCropsCeiling == 4,
              "snapshot_max_crops 4 is accepted");
        Sos1Config untouched_margin = defaults;
        CHECK(!load_sos1_config(write_temp("margin_bad.json", R"({"pet_alone":{"snapshot_crop_margin":1.5}})"),
                                untouched_margin, error) && same(untouched_margin, defaults),
              "snapshot_crop_margin above 1 is rejected");
    }

    // The shipped file must not drift from the compiled defaults.
    Sos1Config loaded;
    CHECK(load_sos1_config(shipped, loaded, error), "shipped config/sos1_pet_alone.json loads");
    CHECK(same(loaded, defaults), "shipped JSON equals the compiled defaults");

    // Overrides come from the file.
    const std::string custom = write_temp(
        "custom.json",
        R"({"version":1,"occupancy":{"max_count":12,"empty_reconcile_s":30,"idle_person_interval_ms":500},
            "pet_alone":{"enable":true,"alone_hold_s":8.5,"require_certain_count":0}})");
    Sos1Config overridden;
    CHECK(load_sos1_config(custom, overridden, error), "custom config loads");
    CHECK(overridden.occupancy.max_count == 12 && overridden.occupancy.empty_reconcile_s == 30.0 &&
              overridden.occupancy.idle_person_interval_ms == 500.0 &&
              overridden.occupancy.empty_max_gap_ms == 1500.0,
          "occupancy values override, missing keys keep the default");
    CHECK(overridden.pet.enable && overridden.pet.alone_hold_s == 8.5 &&
              !overridden.pet.require_certain_count && overridden.pet.cooldown_s == 30.0,
          "pet values override, bool accepts true and 0");
    CHECK(resolve_max_count(overridden.occupancy, 14) == 12 &&
              resolve_max_count(defaults.occupancy, 15) == 14,
          "max_count 14 by default (anh Sy), an override wins");
    OccupancyGuardConfig zero;
    zero.max_count = 0;
    CHECK(resolve_max_count(zero, 14) == 14, "max_count 0 falls back to --traffic-cabin-capacity");
    Sos1Config strict_door;
    CHECK(load_sos1_config(write_temp("door.json", R"({"occupancy":{"require_known_door":false}})"),
                           strict_door, error) && !strict_door.occupancy.require_known_door,
          "require_known_door can be switched off in the JSON");

    // Rejections leave the output untouched and say why.
    Sos1Config untouched = defaults;
    CHECK(!load_sos1_config(write_temp("bad1.json", R"({"pet_alone":{"alone_hold_s":-1}})"),
                            untouched, error) && !error.empty() && same(untouched, defaults),
          "negative alone_hold_s rejected");
    CHECK(!load_sos1_config(write_temp("bad2.json", R"({"pet_alone":{"animal_window_runs":3,
                                       "animal_window_min_hits":4}})"),
                            untouched, error),
          "min_hits above window rejected");
    CHECK(!load_sos1_config(write_temp("bad3.json", R"({"occupancy":{"empty_reconcile_s":"20"}})"),
                            untouched, error),
          "string where a number is required rejected");
    CHECK(!load_sos1_config(write_temp("bad4.json", R"({"occupancy":{"idle_person_interval_ms":2000}})"),
                            untouched, error),
          "idle interval above empty_max_gap_ms rejected (window could never fill)");
    CHECK(!load_sos1_config(write_temp("bad5.json", "{not json"), untouched, error),
          "malformed JSON rejected");
    CHECK(!load_sos1_config(write_temp("bad6.json", R"({"version":2})"), untouched, error),
          "unknown version rejected");
    CHECK(!load_sos1_config("/nonexistent/sos1.json", untouched, error), "missing file rejected");
    CHECK(same(untouched, defaults), "failed loads never modify the output");

    fs::remove_all(fs::temp_directory_path() / ("sos1-config-" + std::to_string(getpid())));
    std::printf("\n[test_sos1_config] %d checks, %d failed\n", checks, failed);
    return failed ? 1 : 0;
}
