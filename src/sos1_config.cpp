#include "sos1_config.h"

#include "json_minimal.h"

#include <cmath>
#include <fstream>
#include <sstream>

namespace jm = json_minimal;

namespace {

bool read_number(const jm::JsonValue& section, const char* key, double& out, std::string& error) {
    const jm::JsonValue* value = jm::find(section, key);
    if (!value) return true; // keep default
    if (value->type != jm::JsonType::Number || !std::isfinite(value->number)) {
        error = std::string("'") + key + "' must be a finite number";
        return false;
    }
    out = value->number;
    return true;
}

bool read_int(const jm::JsonValue& section, const char* key, int& out, std::string& error) {
    const jm::JsonValue* value = jm::find(section, key);
    if (!value) return true;
    if (!jm::as_int(*value, out)) {
        error = std::string("'") + key + "' must be an integer";
        return false;
    }
    return true;
}

bool read_bool(const jm::JsonValue& section, const char* key, bool& out, std::string& error) {
    const jm::JsonValue* value = jm::find(section, key);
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

bool validate_sos1_config(const Sos1Config& cfg, std::string& error) {
    const OccupancyGuardConfig& o = cfg.occupancy;
    const PetAloneConfig&       p = cfg.pet;
    if (o.max_count < 0) {
        error = "occupancy.max_count must be >= 0 (0 = use traffic cabin capacity)";
        return false;
    }
    if (!(o.empty_reconcile_s > 0.0)) {
        error = "occupancy.empty_reconcile_s must be > 0";
        return false;
    }
    if (!(o.empty_max_gap_ms > 0.0)) {
        error = "occupancy.empty_max_gap_ms must be > 0";
        return false;
    }
    if (o.idle_person_interval_ms < 0.0) {
        error = "occupancy.idle_person_interval_ms must be >= 0";
        return false;
    }
    if (o.idle_person_interval_ms > 0.0 && o.idle_person_interval_ms > o.empty_max_gap_ms) {
        error = "occupancy.idle_person_interval_ms must not exceed empty_max_gap_ms, otherwise the "
                "visual-empty window can never be satisfied while Idle";
        return false;
    }
    if (!(p.alone_hold_s > 0.0) || !(p.end_clear_s > 0.0) || p.cooldown_s < 0.0 ||
        !(p.animal_clear_s > 0.0)) {
        error = "pet_alone: alone_hold_s, end_clear_s and animal_clear_s must be > 0, "
                "cooldown_s must be >= 0";
        return false;
    }
    if (p.animal_window_runs < 1 || p.animal_window_runs > 64 || p.animal_window_min_hits < 1 ||
        p.animal_window_min_hits > p.animal_window_runs) {
        error = "pet_alone: require 1 <= animal_window_min_hits <= animal_window_runs <= 64";
        return false;
    }
    if (!(p.snapshot_crop_margin >= 0.0 && p.snapshot_crop_margin <= 1.0)) {
        error = "pet_alone.snapshot_crop_margin must be in [0, 1]";
        return false;
    }
    if (!(p.snapshot_max_area_frac > 0.0 && p.snapshot_max_area_frac <= 0.5)) {
        error = "pet_alone.snapshot_max_area_frac must be in (0, 0.5]: a crop of more than half the "
                "frame is not a crop";
        return false;
    }
    if (p.snapshot_max_crops < 1 || p.snapshot_max_crops > kSnapshotMaxCropsCeiling) {
        error = "pet_alone.snapshot_max_crops must be in [1, 4]";
        return false;
    }
    if (p.event_queue_capacity < 1 || p.event_queue_capacity > 4096) {
        error = "pet_alone.event_queue_capacity must be in [1, 4096]";
        return false;
    }
    return true;
}

bool load_sos1_config(const std::string& path, Sos1Config& out, std::string& error) {
    std::ifstream input(path);
    if (!input) {
        error = "cannot open SOS-1 config";
        return false;
    }
    std::ostringstream contents;
    contents << input.rdbuf();
    jm::JsonParser parser(contents.str());
    jm::JsonValue  root;
    if (!parser.parse(root, error)) return false;
    if (root.type != jm::JsonType::Object) {
        error = "SOS-1 config root must be an object";
        return false;
    }

    Sos1Config           loaded;
    const jm::JsonValue* version = jm::find(root, "version");
    int                  version_number = 0;
    if (version && (!jm::as_int(*version, version_number) || version_number != 1)) {
        error = "unsupported SOS-1 config version";
        return false;
    }

    if (const jm::JsonValue* occ = jm::find(root, "occupancy")) {
        if (occ->type != jm::JsonType::Object) {
            error = "'occupancy' must be an object";
            return false;
        }
        if (!read_int(*occ, "max_count", loaded.occupancy.max_count, error) ||
            !read_number(*occ, "empty_reconcile_s", loaded.occupancy.empty_reconcile_s, error) ||
            !read_number(*occ, "empty_max_gap_ms", loaded.occupancy.empty_max_gap_ms, error) ||
            !read_number(*occ, "idle_person_interval_ms", loaded.occupancy.idle_person_interval_ms,
                         error) ||
            !read_bool(*occ, "require_known_door", loaded.occupancy.require_known_door, error)) {
            return false;
        }
    }
    if (const jm::JsonValue* pet = jm::find(root, "pet_alone")) {
        if (pet->type != jm::JsonType::Object) {
            error = "'pet_alone' must be an object";
            return false;
        }
        PetAloneConfig& p = loaded.pet;
        if (!read_bool(*pet, "enable", p.enable, error) ||
            !read_number(*pet, "alone_hold_s", p.alone_hold_s, error) ||
            !read_number(*pet, "end_clear_s", p.end_clear_s, error) ||
            !read_number(*pet, "cooldown_s", p.cooldown_s, error) ||
            !read_int(*pet, "animal_window_runs", p.animal_window_runs, error) ||
            !read_int(*pet, "animal_window_min_hits", p.animal_window_min_hits, error) ||
            !read_number(*pet, "animal_clear_s", p.animal_clear_s, error) ||
            !read_bool(*pet, "require_certain_count", p.require_certain_count, error) ||
            !read_number(*pet, "snapshot_crop_margin", p.snapshot_crop_margin, error) ||
            !read_number(*pet, "snapshot_max_area_frac", p.snapshot_max_area_frac, error) ||
            !read_int(*pet, "snapshot_max_crops", p.snapshot_max_crops, error) ||
            !read_int(*pet, "event_queue_capacity", p.event_queue_capacity, error)) {
            return false;
        }
    }
    if (!validate_sos1_config(loaded, error)) return false;
    out = loaded;
    error.clear();
    return true;
}

int resolve_max_count(const OccupancyGuardConfig& cfg, int traffic_cabin_capacity) {
    return cfg.max_count > 0 ? cfg.max_count : traffic_cabin_capacity;
}
