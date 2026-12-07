#include "fall_config.h"

#include "json_minimal.h"

#include <cmath>
#include <fstream>
#include <sstream>

namespace jm = json_minimal;

namespace {

bool read_number(const jm::JsonValue& root, const char* key, double& out, std::string& error) {
    const jm::JsonValue* value = jm::find(root, key);
    if (!value) return true;
    if (value->type != jm::JsonType::Number || !std::isfinite(value->number)) {
        error = std::string("'") + key + "' must be a finite number";
        return false;
    }
    out = value->number;
    return true;
}

bool read_int(const jm::JsonValue& root, const char* key, int& out, std::string& error) {
    const jm::JsonValue* value = jm::find(root, key);
    if (!value) return true;
    if (!jm::as_int(*value, out)) {
        error = std::string("'") + key + "' must be an integer";
        return false;
    }
    return true;
}

bool read_bool(const jm::JsonValue& root, const char* key, bool& out, std::string& error) {
    const jm::JsonValue* value = jm::find(root, key);
    if (!value) return true;
    if (value->type == jm::JsonType::Bool) {
        out = value->boolean;
        return true;
    }
    int as_number = 0;
    if (jm::as_int(*value, as_number) && (as_number == 0 || as_number == 1)) {
        out = as_number == 1;
        return true;
    }
    error = std::string("'") + key + "' must be true/false or 0/1";
    return false;
}

} // namespace

bool validate_fall_config(const FallConfig& c, std::string& error) {
    const auto fraction = [](double v) { return v > 0.0 && v <= 1.0; };
    if (!(c.fall_window_ms >= 200.0 && c.fall_window_ms <= 10000.0)) {
        error = "fall_window_ms must be in [200, 10000]";
        return false;
    }
    if (!fraction(c.h_drop_ratio) || !fraction(c.still_h_max) || !fraction(c.recover_h_min)) {
        error = "h_drop_ratio, still_h_max and recover_h_min must be in (0, 1]";
        return false;
    }
    if (!(c.h_drop_ratio <= c.still_h_max && c.still_h_max < c.recover_h_min)) {
        error = "require h_drop_ratio <= still_h_max < recover_h_min";
        return false;
    }
    if (!(c.ar_min > 0.0) || !(c.ar_gain >= 1.0) || !(c.ar_stand_max > 0.0) ||
        !(c.ar_stand_max < c.ar_min)) {
        error = "require ar_min > 0, ar_gain >= 1 and 0 < ar_stand_max < ar_min";
        return false;
    }
    if (!(c.top_speed > 0.0) || c.fast_pairs_min < 1 || c.fast_pairs_min > 16 ||
        c.foot_rise_max < 0.0) {
        error = "require top_speed > 0, 1 <= fast_pairs_min <= 16, foot_rise_max >= 0";
        return false;
    }
    if (!(c.ref_start_s > c.ref_end_s) || c.ref_end_s < 0.0 || c.min_ref_samples < 2) {
        error = "require ref_start_s > ref_end_s >= 0 and min_ref_samples >= 2";
        return false;
    }
    if (!(c.history_s >= c.ref_start_s) || c.max_tracks < 1 || c.max_tracks > 256 ||
        c.max_samples < 8 || c.max_samples > 4096) {
        error = "require history_s >= ref_start_s, max_tracks in [1, 256], max_samples in [8, 4096]";
        return false;
    }
    if (c.handoff_ms < 0.0 || c.handoff_radius < 0.0) {
        error = "handoff_ms and handoff_radius must be >= 0";
        return false;
    }
    if (!(c.still_s >= 1.0 && c.still_s <= 120.0) || c.door_open_extra_s < 0.0) {
        error = "still_s must be in [1, 120] and door_open_extra_s >= 0";
        return false;
    }
    if (!(c.still_move_max > 0.0) || !(c.recover_hold_s > 0.0) || !fraction(c.min_real_ratio)) {
        error = "require still_move_max > 0, recover_hold_s > 0, min_real_ratio in (0, 1]";
        return false;
    }
    if (c.lost_hold_extra_s < 0.0 || !(c.end_missing_s > 0.0) ||
        !(c.candidate_max_s > c.still_s + c.door_open_extra_s)) {
        error = "require lost_hold_extra_s >= 0, end_missing_s > 0 and "
                "candidate_max_s > still_s + door_open_extra_s";
        return false;
    }
    if (c.edge_margin < 0.0 || c.edge_margin >= 0.5 || !fraction(c.overlap_iou)) {
        error = "require edge_margin in [0, 0.5) and overlap_iou in (0, 1]";
        return false;
    }
    if (c.cooldown_s < 0.0 || c.cooldown_radius < 0.0 || c.min_sample_interval_ms < 0.0) {
        error = "cooldown_s, cooldown_radius and min_sample_interval_ms must be >= 0";
        return false;
    }
    if (!fraction(c.burst_hr_drop) || c.burst_top_speed < 0.0 || c.burst_hold_ms < 0.0 ||
        !(c.burst_interval_ms > 0.0)) {
        error = "require burst_hr_drop in (0, 1], burst_top_speed >= 0, burst_hold_ms >= 0, "
                "burst_interval_ms > 0";
        return false;
    }
    return true;
}

bool load_fall_config(const std::string& path, FallConfig& out, std::string& error) {
    std::ifstream input(path);
    if (!input) {
        error = "cannot open fall config";
        return false;
    }
    std::ostringstream contents;
    contents << input.rdbuf();
    jm::JsonParser parser(contents.str());
    jm::JsonValue  root;
    if (!parser.parse(root, error)) return false;
    if (root.type != jm::JsonType::Object) {
        error = "fall config root must be an object";
        return false;
    }

    int                  version_number = 0;
    const jm::JsonValue* version        = jm::find(root, "version");
    if (version && (!jm::as_int(*version, version_number) || version_number != 1)) {
        error = "unsupported fall config version";
        return false;
    }

    FallConfig c;
    const bool ok =
        read_bool(root, "enable", c.enable, error) &&
        read_number(root, "fall_window_ms", c.fall_window_ms, error) &&
        read_number(root, "h_drop_ratio", c.h_drop_ratio, error) &&
        read_number(root, "ar_min", c.ar_min, error) &&
        read_number(root, "ar_gain", c.ar_gain, error) &&
        read_number(root, "ar_stand_max", c.ar_stand_max, error) &&
        read_number(root, "top_speed", c.top_speed, error) &&
        read_int(root, "fast_pairs_min", c.fast_pairs_min, error) &&
        read_number(root, "foot_rise_max", c.foot_rise_max, error) &&
        read_number(root, "ref_start_s", c.ref_start_s, error) &&
        read_number(root, "ref_end_s", c.ref_end_s, error) &&
        read_int(root, "min_ref_samples", c.min_ref_samples, error) &&
        read_number(root, "history_s", c.history_s, error) &&
        read_int(root, "max_tracks", c.max_tracks, error) &&
        read_int(root, "max_samples", c.max_samples, error) &&
        read_number(root, "handoff_ms", c.handoff_ms, error) &&
        read_number(root, "handoff_radius", c.handoff_radius, error) &&
        read_number(root, "still_s", c.still_s, error) &&
        read_number(root, "door_open_extra_s", c.door_open_extra_s, error) &&
        read_number(root, "still_move_max", c.still_move_max, error) &&
        read_number(root, "still_h_max", c.still_h_max, error) &&
        read_number(root, "recover_h_min", c.recover_h_min, error) &&
        read_number(root, "recover_hold_s", c.recover_hold_s, error) &&
        read_number(root, "min_real_ratio", c.min_real_ratio, error) &&
        read_number(root, "lost_hold_extra_s", c.lost_hold_extra_s, error) &&
        read_number(root, "end_missing_s", c.end_missing_s, error) &&
        read_number(root, "candidate_max_s", c.candidate_max_s, error) &&
        read_number(root, "edge_margin", c.edge_margin, error) &&
        read_number(root, "overlap_iou", c.overlap_iou, error) &&
        read_number(root, "cooldown_s", c.cooldown_s, error) &&
        read_number(root, "cooldown_radius", c.cooldown_radius, error) &&
        read_number(root, "min_sample_interval_ms", c.min_sample_interval_ms, error) &&
        read_number(root, "burst_hr_drop", c.burst_hr_drop, error) &&
        read_number(root, "burst_top_speed", c.burst_top_speed, error) &&
        read_number(root, "burst_hold_ms", c.burst_hold_ms, error) &&
        read_number(root, "burst_interval_ms", c.burst_interval_ms, error);
    if (!ok) return false;
    if (!validate_fall_config(c, error)) return false;
    out = c;
    error.clear();
    return true;
}
