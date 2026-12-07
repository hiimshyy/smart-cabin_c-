// Retention periods come from JSON, not from code (RET-R1).
//   test_retention_config [config/retention.json]

#include "retention_config.h"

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
        fs::temp_directory_path() / ("retention-config-" + std::to_string(getpid()));
    fs::create_directories(dir);
    const fs::path path = dir / name;
    std::ofstream(path) << body;
    return path.string();
}

static bool same(const RetentionConfig& a, const RetentionConfig& b) {
    return a.match_events_days == b.match_events_days &&
           a.match_event_snapshot_days == b.match_event_snapshot_days &&
           a.trip_face_image_days == b.trip_face_image_days &&
           a.trip_embedding_days == b.trip_embedding_days && a.trip_days == b.trip_days &&
           a.visitor_embedding_days == b.visitor_embedding_days && a.audit_days == b.audit_days &&
           a.record_video_days == b.record_video_days &&
           a.animal_snapshot_days == b.animal_snapshot_days &&
           a.inactive_resident_days == b.inactive_resident_days &&
           a.stale_resident_days == b.stale_resident_days &&
           a.delete_orphan_match_events == b.delete_orphan_match_events &&
           a.batch_rows == b.batch_rows && a.interval_s == b.interval_s &&
           a.face_scan_rows == b.face_scan_rows;
}

int main(int argc, char** argv) {
    const std::string shipped = argc > 1 ? argv[1] : "config/retention.json";
    std::string       error;

    // Table of spec 04 section 4 (proposal, not yet approved).
    const RetentionConfig defaults;
    CHECK(defaults.match_events_days == 30 && defaults.match_event_snapshot_days == 7 &&
              defaults.trip_face_image_days == 30 && defaults.trip_embedding_days == 90 &&
              defaults.trip_days == 730 && defaults.visitor_embedding_days == 90 &&
              defaults.audit_days == 730 && defaults.record_video_days == 7 &&
              defaults.animal_snapshot_days == 30 && defaults.inactive_resident_days == 30 &&
              defaults.stale_resident_days == 365 && defaults.delete_orphan_match_events &&
              defaults.batch_rows == 500 && defaults.interval_s == 3600,
          "defaults follow spec 04 section 4");
    CHECK(validate_retention_config(defaults, error), "defaults validate");

    RetentionConfig loaded;
    CHECK(load_retention_config(shipped, loaded, error), "shipped config/retention.json loads");
    CHECK(same(loaded, defaults), "shipped JSON equals the compiled defaults");

    RetentionConfig custom;
    CHECK(load_retention_config(write_temp("custom.json",
                                           R"({"version":1,"match_events_days":14,"trip_embedding_days":60,
                                               "record_video_days":0,"delete_orphan_match_events":false,
                                               "batch_rows":100})"),
                                custom, error),
          "custom config loads");
    CHECK(custom.match_events_days == 14 && custom.trip_embedding_days == 60 &&
              custom.record_video_days == 0 && !custom.delete_orphan_match_events &&
              custom.batch_rows == 100 && custom.audit_days == 730,
          "values override, missing keys keep the default, 0 disables a rule");

    RetentionConfig untouched = defaults;
    struct Bad {
        const char* name;
        const char* body;
        const char* why;
    } const bad[] = {
        {"b1.json", R"({"match_events_days":-1})", "negative days"},
        {"b2.json", R"({"match_events_days":999999})", "absurd days"},
        {"b3.json", R"({"match_events_days":10,"match_event_snapshot_days":20})", "snapshot period longer than the row"},
        {"b4.json", R"({"batch_rows":0})", "batch_rows < 1"},
        {"b5.json", R"({"interval_s":5})", "interval_s < 60"},
        {"b6.json", R"({"trip_days":"730"})", "string instead of integer"},
        {"b7.json", R"({"version":2})", "unknown version"},
        {"b8.json", "{oops", "malformed JSON"},
        {"b9.json", R"({"delete_orphan_match_events":"yes"})", "bad boolean"},
    };
    for (const Bad& item : bad) {
        error.clear();
        CHECK(!load_retention_config(write_temp(item.name, item.body), untouched, error) && !error.empty(),
              item.why);
    }
    CHECK(!load_retention_config("/nonexistent/retention.json", untouched, error), "missing file rejected");
    CHECK(same(untouched, defaults), "failed loads never modify the output");

    fs::remove_all(fs::temp_directory_path() / ("retention-config-" + std::to_string(getpid())));
    std::printf("\n[test_retention_config] %d checks, %d failed\n", checks, failed);
    return failed ? 1 : 0;
}
