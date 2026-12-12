// Fall thresholds come from JSON, not from code (trip-based SOS-2, config version 2).
// Run from the repo root:
//   test_fall_config config/fall_detection.json config/fall_detection_replay.json

#include "fall_config.h"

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
    static const fs::path dir =
        fs::temp_directory_path() / ("fall-config-" + std::to_string(getpid()));
    fs::create_directories(dir);
    const fs::path path = dir / name;
    std::ofstream(path) << body;
    return path.string();
}

static bool near(double a, double b) {
    return std::fabs(a - b) < 1e-3;
}

// Field by field, so a drift between the struct defaults and the shipped JSON is named.
static bool same(const FallConfig& a, const FallConfig& b) {
    return a.enable == b.enable && near(a.stop_hold_s, b.stop_hold_s) &&
           near(a.min_run_s, b.min_run_s) && near(a.min_onboard_run_s, b.min_onboard_run_s) &&
           near(a.signal_max_age_s, b.signal_max_age_s) && near(a.lie_ar_min, b.lie_ar_min) &&
           near(a.sit_h_ratio, b.sit_h_ratio) && near(a.ar_stand_max, b.ar_stand_max) &&
           a.min_ref_samples == b.min_ref_samples && near(a.recover_h_min, b.recover_h_min) &&
           near(a.edge_margin, b.edge_margin) && near(a.overlap_iou, b.overlap_iou) &&
           near(a.low_hold_s, b.low_hold_s) && near(a.low_gap_s, b.low_gap_s) &&
           near(a.evidence_max_age_ms, b.evidence_max_age_ms) &&
           near(a.min_real_ratio, b.min_real_ratio) &&
           a.log_post_trip_standing == b.log_post_trip_standing &&
           near(a.recover_hold_s, b.recover_hold_s) && near(a.recover_max_gap_ms, b.recover_max_gap_ms) && near(a.end_missing_s, b.end_missing_s) &&
           near(a.lost_hold_s, b.lost_hold_s) && near(a.handoff_ms, b.handoff_ms) &&
           near(a.handoff_radius, b.handoff_radius) && a.max_tracks == b.max_tracks &&
           a.max_samples == b.max_samples && near(a.min_sample_interval_ms, b.min_sample_interval_ms);
}

int main(int argc, char** argv) {
    const std::string shipped = argc > 1 ? argv[1] : "config/fall_detection.json";
    const std::string replay  = argc > 2 ? argv[2] : "config/fall_detection_replay.json";
    std::string       error;

    const FallConfig defaults;
    // The proposed (not yet frozen) values: anh Sy's rule with stop_hold_s default 30 (20..60).
    CHECK(!defaults.enable && defaults.stop_hold_s == 30.0 && defaults.min_run_s == 3.0 &&
              defaults.min_onboard_run_s == 3.0 && defaults.low_hold_s == 5.0 &&
              defaults.min_sample_interval_ms == 0.0 && defaults.recover_hold_s == 2.0 &&
              defaults.evidence_max_age_ms == 1000.0 && defaults.recover_max_gap_ms == 600.0 &&
              defaults.log_post_trip_standing,
          "defaults follow the spec proposal (disabled by default until enabled)");
    CHECK(validate_fall_config(defaults, error), "defaults validate");

    FallConfig loaded;
    CHECK(load_fall_config(shipped, loaded, error), "shipped config/fall_detection.json loads");
    CHECK(same(loaded, defaults), "shipped JSON equals the compiled defaults");

    FallConfig replay_cfg;
    CHECK(load_fall_config(replay, replay_cfg, error), "replay config loads");
    FallConfig expected_replay = defaults;
    expected_replay.min_sample_interval_ms = 200.0;
    CHECK(same(replay_cfg, expected_replay), "replay config only changes min_sample_interval_ms=200");

    // stop_hold_s is sweepable 20..60 s from the file.
    for (const char* text : {"20", "30", "45", "60"}) {
        FallConfig        sweep;
        const std::string path =
            write_temp((std::string("hold") + text + ".json").c_str(),
                       std::string("{\"version\":2,\"stop_hold_s\":") + text + "}");
        CHECK(load_fall_config(path, sweep, error) && near(sweep.stop_hold_s, std::stod(text)) &&
                  sweep.low_hold_s == defaults.low_hold_s,
              "stop_hold_s override loads, other keys keep defaults");
    }
    FallConfig on;
    CHECK(load_fall_config(write_temp("on.json", R"({"enable":true})"), on, error) && on.enable,
          "enable=true is accepted");
    FallConfig off;
    CHECK(load_fall_config(write_temp("off.json", R"({"enable":false,"log_post_trip_standing":0})"),
                           off, error) &&
              !off.enable && !off.log_post_trip_standing,
          "enable=false and log_post_trip_standing=0 are accepted");

    // The old rule's keys are gone: they are ignored, never an error, and change nothing.
    FallConfig legacy;
    CHECK(load_fall_config(write_temp("legacy.json", R"({"version":2,"still_s":99,"cooldown_s":5})"),
                           legacy, error) &&
              same(legacy, defaults),
          "keys of the removed rapid-drop rule are ignored");

    // Rejections leave the output untouched and say why.
    FallConfig untouched = defaults;
    struct Bad {
        const char* name;
        const char* body;
        const char* why;
    } const bad[] = {
        {"b1.json", R"({"stop_hold_s":0.5})", "stop_hold_s below 1 s"},
        {"b2.json", R"({"stop_hold_s":"30"})", "string instead of number"},
        {"b3.json", R"({"stop_hold_s":601})", "stop_hold_s above 600 s"},
        {"b4.json", R"({"sit_h_ratio":0.9})", "sit_h_ratio not below recover_h_min"},
        {"b5.json", R"({"lie_ar_min":0.5})", "lie_ar_min not above ar_stand_max"},
        {"b6.json", R"({"min_ref_samples":1})", "min_ref_samples < 2"},
        {"b7.json", R"({"max_tracks":0})", "max_tracks < 1"},
        {"b8.json", R"({"min_ref_samples":2.5})", "min_ref_samples not an integer"},
        {"b9.json", R"({"version":1})", "version 1 (the removed rule) is refused"},
        {"b10.json", "{not json", "malformed JSON"},
        {"b11.json", R"({"evidence_max_age_ms":0})", "evidence_max_age_ms 0"},
        {"b12.json", R"({"min_real_ratio":0})", "min_real_ratio 0"},
        {"b13.json", R"({"signal_max_age_s":0})", "signal_max_age_s below 1 s"},
        {"b14.json", R"({"recover_hold_s":0})", "recover_hold_s 0"},
        {"b16.json", R"({"recover_max_gap_ms":0})", "recover_max_gap_ms 0"},
        {"b15.json", R"({"min_sample_interval_ms":-1})", "negative sample interval"},
    };
    for (const Bad& item : bad) {
        error.clear();
        CHECK(!load_fall_config(write_temp(item.name, item.body), untouched, error) && !error.empty(),
              item.why);
    }
    CHECK(!load_fall_config("/nonexistent/fall.json", untouched, error), "missing file rejected");
    CHECK(same(untouched, defaults), "failed loads never modify the output");

    fs::remove_all(fs::temp_directory_path() / ("fall-config-" + std::to_string(getpid())));
    std::printf("\n[test_fall_config] %d checks, %d failed\n", checks, failed);
    return failed ? 1 : 0;
}
