// Fall thresholds come from JSON, not from code.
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
    return a.enable == b.enable && near(a.fall_window_ms, b.fall_window_ms) &&
           near(a.h_drop_ratio, b.h_drop_ratio) && near(a.ar_min, b.ar_min) &&
           near(a.ar_gain, b.ar_gain) && near(a.ar_stand_max, b.ar_stand_max) &&
           near(a.top_speed, b.top_speed) && a.fast_pairs_min == b.fast_pairs_min &&
           near(a.foot_rise_max, b.foot_rise_max) && near(a.ref_start_s, b.ref_start_s) &&
           near(a.ref_end_s, b.ref_end_s) && a.min_ref_samples == b.min_ref_samples &&
           near(a.history_s, b.history_s) && a.max_tracks == b.max_tracks &&
           a.max_samples == b.max_samples && near(a.handoff_ms, b.handoff_ms) &&
           near(a.handoff_radius, b.handoff_radius) && near(a.still_s, b.still_s) &&
           near(a.door_open_extra_s, b.door_open_extra_s) &&
           near(a.still_move_max, b.still_move_max) && near(a.still_h_max, b.still_h_max) &&
           near(a.recover_h_min, b.recover_h_min) && near(a.recover_hold_s, b.recover_hold_s) &&
           near(a.min_real_ratio, b.min_real_ratio) &&
           near(a.lost_hold_extra_s, b.lost_hold_extra_s) &&
           near(a.end_missing_s, b.end_missing_s) && near(a.candidate_max_s, b.candidate_max_s) &&
           near(a.edge_margin, b.edge_margin) && near(a.overlap_iou, b.overlap_iou) &&
           near(a.cooldown_s, b.cooldown_s) && near(a.cooldown_radius, b.cooldown_radius) &&
           near(a.min_sample_interval_ms, b.min_sample_interval_ms) &&
           near(a.burst_hr_drop, b.burst_hr_drop) && near(a.burst_top_speed, b.burst_top_speed) &&
           near(a.burst_hold_ms, b.burst_hold_ms) && near(a.burst_interval_ms, b.burst_interval_ms);
}

int main(int argc, char** argv) {
    const std::string shipped = argc > 1 ? argv[1] : "config/fall_detection.json";
    const std::string replay  = argc > 2 ? argv[2] : "config/fall_detection_replay.json";
    std::string       error;

    const FallConfig defaults;
    // The proposed (not yet frozen) values of spec 03 / the Research brief.
    CHECK(defaults.still_s == 10.0 && defaults.h_drop_ratio == 0.60 && defaults.ar_min == 0.9 &&
              defaults.ar_gain == 1.6 && defaults.top_speed == 0.8 &&
              defaults.fall_window_ms == 1500.0 && defaults.handoff_ms == 2000.0 &&
              defaults.min_sample_interval_ms == 0.0 && defaults.door_open_extra_s == 5.0 &&
              defaults.cooldown_s == 30.0 && defaults.recover_hold_s == 2.0,
          "defaults follow the spec proposal");
    CHECK(validate_fall_config(defaults, error), "defaults validate");

    FallConfig loaded;
    CHECK(load_fall_config(shipped, loaded, error), "shipped config/fall_detection.json loads");
    CHECK(same(loaded, defaults), "shipped JSON equals the compiled defaults");

    FallConfig replay_cfg;
    CHECK(load_fall_config(replay, replay_cfg, error), "replay config loads");
    FallConfig expected_replay = defaults;
    expected_replay.min_sample_interval_ms = 200.0;
    CHECK(same(replay_cfg, expected_replay), "replay config only changes min_sample_interval_ms=200");

    // still_s is sweepable 8..12 s from the file.
    for (const char* text : {"8", "10", "12"}) {
        FallConfig sweep;
        const std::string path =
            write_temp((std::string("still") + text + ".json").c_str(),
                       std::string("{\"version\":1,\"still_s\":") + text + "}");
        CHECK(load_fall_config(path, sweep, error) && near(sweep.still_s, std::stod(text)) &&
                  sweep.top_speed == defaults.top_speed,
              "still_s override loads, other keys keep defaults");
    }
    FallConfig off;
    CHECK(load_fall_config(write_temp("off.json", R"({"enable":false,"burst_hold_ms":0})"), off, error) &&
              !off.enable && off.burst_hold_ms == 0.0,
          "enable=false and burst_hold_ms=0 are accepted");

    // Rejections leave the output untouched and say why.
    FallConfig untouched = defaults;
    struct Bad {
        const char* name;
        const char* body;
        const char* why;
    } const bad[] = {
        {"b1.json", R"({"still_s":0.5})", "still_s below 1 s"},
        {"b2.json", R"({"still_s":"10"})", "string instead of number"},
        {"b3.json", R"({"h_drop_ratio":0.9})", "h_drop_ratio above still_h_max"},
        {"b4.json", R"({"recover_h_min":0.7})", "recover_h_min below still_h_max"},
        {"b5.json", R"({"ar_min":0.5})", "ar_min not above ar_stand_max"},
        {"b6.json", R"({"ref_start_s":0.5})", "ref window inverted"},
        {"b7.json", R"({"max_tracks":0})", "max_tracks < 1"},
        {"b8.json", R"({"fast_pairs_min":1.5})", "fast_pairs_min not an integer"},
        {"b9.json", R"({"candidate_max_s":10})", "candidate_max_s not above still_s"},
        {"b10.json", R"({"version":2})", "unknown version"},
        {"b11.json", "{not json", "malformed JSON"},
        {"b12.json", R"({"burst_interval_ms":0})", "burst_interval_ms <= 0"},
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
