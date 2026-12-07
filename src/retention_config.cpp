#include "retention_config.h"

#include "json_minimal.h"

#include <fstream>
#include <sstream>

namespace jm = json_minimal;

namespace {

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

bool validate_retention_config(const RetentionConfig& c, std::string& error) {
    const int days[] = {c.match_events_days,  c.match_event_snapshot_days, c.trip_face_image_days,
                        c.trip_embedding_days, c.trip_days,                c.visitor_embedding_days,
                        c.audit_days,          c.record_video_days,        c.animal_snapshot_days,
                        c.inactive_resident_days, c.stale_resident_days};
    for (const int value : days) {
        if (value < 0 || value > 36500) {
            error = "retention days must be in [0, 36500] (0 = not applied)";
            return false;
        }
    }
    if (c.match_events_days > 0 && c.match_event_snapshot_days > c.match_events_days) {
        error = "match_event_snapshot_days must not exceed match_events_days";
        return false;
    }
    if (c.batch_rows < 1 || c.batch_rows > 100000) {
        error = "batch_rows must be in [1, 100000]";
        return false;
    }
    if (c.interval_s < 60 || c.interval_s > 7 * 86400) {
        error = "interval_s must be in [60, 604800]";
        return false;
    }
    if (c.face_scan_rows < 0 || c.face_scan_rows > 1000000) {
        error = "face_scan_rows must be in [0, 1000000]";
        return false;
    }
    return true;
}

bool load_retention_config(const std::string& path, RetentionConfig& out, std::string& error) {
    std::ifstream input(path);
    if (!input) {
        error = "cannot open retention config";
        return false;
    }
    std::ostringstream contents;
    contents << input.rdbuf();
    jm::JsonParser parser(contents.str());
    jm::JsonValue  root;
    if (!parser.parse(root, error)) return false;
    if (root.type != jm::JsonType::Object) {
        error = "retention config root must be an object";
        return false;
    }
    int                  version_number = 0;
    const jm::JsonValue* version        = jm::find(root, "version");
    if (version && (!jm::as_int(*version, version_number) || version_number != 1)) {
        error = "unsupported retention config version";
        return false;
    }

    RetentionConfig c;
    const bool      ok =
        read_int(root, "match_events_days", c.match_events_days, error) &&
        read_int(root, "match_event_snapshot_days", c.match_event_snapshot_days, error) &&
        read_int(root, "trip_face_image_days", c.trip_face_image_days, error) &&
        read_int(root, "trip_embedding_days", c.trip_embedding_days, error) &&
        read_int(root, "trip_days", c.trip_days, error) &&
        read_int(root, "visitor_embedding_days", c.visitor_embedding_days, error) &&
        read_int(root, "audit_days", c.audit_days, error) &&
        read_int(root, "record_video_days", c.record_video_days, error) &&
        read_int(root, "animal_snapshot_days", c.animal_snapshot_days, error) &&
        read_int(root, "inactive_resident_days", c.inactive_resident_days, error) &&
        read_int(root, "stale_resident_days", c.stale_resident_days, error) &&
        read_bool(root, "delete_orphan_match_events", c.delete_orphan_match_events, error) &&
        read_int(root, "batch_rows", c.batch_rows, error) &&
        read_int(root, "interval_s", c.interval_s, error) &&
        read_int(root, "face_scan_rows", c.face_scan_rows, error);
    if (!ok) return false;
    if (!validate_retention_config(c, error)) return false;
    out = c;
    error.clear();
    return true;
}
