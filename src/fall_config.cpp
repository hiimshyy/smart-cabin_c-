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
    if (!(c.stop_hold_s >= 1.0 && c.stop_hold_s <= 600.0)) {
        error = "stop_hold_s must be in [1, 600]";
        return false;
    }
    if (!(c.min_run_s >= 0.0 && c.min_run_s <= 600.0) ||
        !(c.min_onboard_run_s >= 0.0 && c.min_onboard_run_s <= 600.0) ||
        !(c.signal_max_age_s >= 1.0 && c.signal_max_age_s <= 600.0)) {
        error = "min_run_s, min_onboard_run_s must be >= 0 and signal_max_age_s in [1, 600]";
        return false;
    }
    if (!(c.lie_ar_min > c.ar_stand_max) || !(c.ar_stand_max > 0.0)) {
        error = "require lie_ar_min > ar_stand_max > 0";
        return false;
    }
    if (!fraction(c.sit_h_ratio) || !fraction(c.recover_h_min) || !(c.sit_h_ratio < c.recover_h_min)) {
        error = "require 0 < sit_h_ratio < recover_h_min <= 1";
        return false;
    }
    if (c.min_ref_samples < 2 || c.min_ref_samples > 64) {
        error = "min_ref_samples must be in [2, 64]";
        return false;
    }
    if (c.edge_margin < 0.0 || c.edge_margin >= 0.5 || !fraction(c.overlap_iou)) {
        error = "require edge_margin in [0, 0.5) and overlap_iou in (0, 1]";
        return false;
    }
    if (!(c.low_hold_s >= 0.0) || !(c.low_gap_s >= 0.0) || !(c.evidence_max_age_ms > 0.0) ||
        !fraction(c.min_real_ratio)) {
        error = "require low_hold_s >= 0, low_gap_s >= 0, evidence_max_age_ms > 0, min_real_ratio in (0, 1]";
        return false;
    }
    if (!(c.recover_max_gap_ms > 0.0) || c.recover_max_gap_ms > 5000.0) {
        error = "recover_max_gap_ms must be in (0, 5000]";
        return false;
    }
    if (!(c.recover_hold_s > 0.0) || !(c.end_missing_s > 0.0) || !(c.lost_hold_s >= 0.0) ||
        c.handoff_ms < 0.0 || c.handoff_radius < 0.0) {
        error = "recover_hold_s and end_missing_s must be > 0; lost_hold_s, handoff_ms, handoff_radius >= 0";
        return false;
    }
    if (c.max_tracks < 1 || c.max_tracks > 256 || c.max_samples < 8 || c.max_samples > 4096) {
        error = "require max_tracks in [1, 256] and max_samples in [8, 4096]";
        return false;
    }
    if (c.min_sample_interval_ms < 0.0) {
        error = "min_sample_interval_ms must be >= 0";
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
    if (version && (!jm::as_int(*version, version_number) || version_number != 2)) {
        error = "unsupported fall config version (expected 2: the trip-based definition)";
        return false;
    }

    FallConfig c;
    const bool ok =
        read_bool(root, "enable", c.enable, error) &&
        read_number(root, "stop_hold_s", c.stop_hold_s, error) &&
        read_number(root, "min_run_s", c.min_run_s, error) &&
        read_number(root, "min_onboard_run_s", c.min_onboard_run_s, error) &&
        read_number(root, "signal_max_age_s", c.signal_max_age_s, error) &&
        read_number(root, "lie_ar_min", c.lie_ar_min, error) &&
        read_number(root, "sit_h_ratio", c.sit_h_ratio, error) &&
        read_number(root, "ar_stand_max", c.ar_stand_max, error) &&
        read_int(root, "min_ref_samples", c.min_ref_samples, error) &&
        read_number(root, "recover_h_min", c.recover_h_min, error) &&
        read_number(root, "edge_margin", c.edge_margin, error) &&
        read_number(root, "overlap_iou", c.overlap_iou, error) &&
        read_number(root, "low_hold_s", c.low_hold_s, error) &&
        read_number(root, "low_gap_s", c.low_gap_s, error) &&
        read_number(root, "evidence_max_age_ms", c.evidence_max_age_ms, error) &&
        read_number(root, "min_real_ratio", c.min_real_ratio, error) &&
        read_bool(root, "log_post_trip_standing", c.log_post_trip_standing, error) &&
        read_number(root, "recover_hold_s", c.recover_hold_s, error) &&
        read_number(root, "recover_max_gap_ms", c.recover_max_gap_ms, error) &&
        read_number(root, "end_missing_s", c.end_missing_s, error) &&
        read_number(root, "lost_hold_s", c.lost_hold_s, error) &&
        read_number(root, "handoff_ms", c.handoff_ms, error) &&
        read_number(root, "handoff_radius", c.handoff_radius, error) &&
        read_int(root, "max_tracks", c.max_tracks, error) &&
        read_int(root, "max_samples", c.max_samples, error) &&
        read_number(root, "min_sample_interval_ms", c.min_sample_interval_ms, error);
    if (!ok) return false;
    if (!validate_fall_config(c, error)) return false;
    out = c;
    error.clear();
    return true;
}