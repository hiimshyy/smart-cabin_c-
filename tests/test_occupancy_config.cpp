#include "occupancy_config.h"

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

static const fs::path& temp_dir() {
    static const fs::path path =
        fs::temp_directory_path() / ("occupancy-config-" + std::to_string(getpid()));
    static const bool created = fs::create_directories(path);
    (void)created;
    return path;
}

static void write_file(const fs::path& path, const std::string& content) {
    std::ofstream output(path);
    output << content;
}

static std::string read_file(const fs::path& path) {
    std::ifstream input(path);
    return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
}

static size_t count_temporary_files(const fs::path& target) {
    const std::string prefix = target.filename().string() + ".tmp.";
    size_t            count  = 0;
    for (const fs::directory_entry& entry : fs::directory_iterator(target.parent_path())) {
        if (entry.path().filename().string().rfind(prefix, 0) == 0) ++count;
    }
    return count;
}

static OccupancyConfig make_config() {
    OccupancyConfig config;
    CountingZone    zone;
    zone.name    = "door";
    zone.polygon = {{0.25f, 0.40f}, {0.75f, 0.40f}, {0.75f, 0.60f}, {0.25f, 0.60f}};
    zone.inside_direction_degrees  = 90.0f;
    zone.min_crossing_displacement = 0.05f;
    config.zones.push_back(std::move(zone));
    return config;
}

static void test_round_trip_and_pixels() {
    std::printf("test_round_trip_and_pixels\n");
    const OccupancyConfig config = make_config();
    const fs::path        path   = temp_dir() / "round-trip.json";
    std::string           error;
    CHECK(save_occupancy_config(path.string(), config, error), "save valid config");

    OccupancyConfig loaded;
    CHECK(load_occupancy_config(path.string(), loaded, error), "load valid config");
    CHECK(loaded.version == 1 && loaded.reference_width == 640 && loaded.reference_height == 480,
          "top-level fields round trip");
    CHECK(loaded.zones.size() == 1 && loaded.zones.front().polygon.size() == 4,
          "single zone round trips");
    const auto pixels = zone_to_pixels(loaded.zones.front(), 640, 480);
    CHECK(pixels.size() == 4 && pixels[0] == cv::Point(160, 192) &&
              pixels[2] == cv::Point(480, 288),
          "normalized polygon scales to frame");
}

static void test_strict_validation() {
    std::printf("test_strict_validation\n");
    std::string       error;
    OccupancyConfig   loaded;
    const std::string prefix =
        R"({"version":1,"reference_width":640,"reference_height":480,"zones":[{"name":"z","polygon":[{"x":0.1,"y":0.1},{"x":0.9,"y":0.1},{"x":0.9,"y":0.9}],"inside_direction_degrees":)";
    const std::string suffix = R"(,"min_crossing_displacement":0}]})";

    write_file(temp_dir() / "bad-version.json",
               R"({"version":9,"reference_width":640,"reference_height":480,"zones":[]})");
    CHECK(!load_occupancy_config((temp_dir() / "bad-version.json").string(), loaded, error),
          "unsupported version rejected");
    write_file(temp_dir() / "fraction-width.json",
               R"({"version":1,"reference_width":640.5,"reference_height":480,"zones":[]})");
    CHECK(!load_occupancy_config((temp_dir() / "fraction-width.json").string(), loaded, error),
          "fractional integer field rejected");
    write_file(temp_dir() / "overflow.json",
               R"({"version":1e999,"reference_width":640,"reference_height":480,"zones":[]})");
    CHECK(!load_occupancy_config((temp_dir() / "overflow.json").string(), loaded, error),
          "out-of-range number rejected without exception");
    write_file(temp_dir() / "malformed-number.json",
               R"({"version":1e,"reference_width":640,"reference_height":480,"zones":[]})");
    CHECK(!load_occupancy_config((temp_dir() / "malformed-number.json").string(), loaded, error),
          "malformed exponent rejected");
    write_file(temp_dir() / "bad-direction.json", prefix + "360" + suffix);
    CHECK(!load_occupancy_config((temp_dir() / "bad-direction.json").string(), loaded, error),
          "direction outside contract rejected");

    OccupancyConfig config = make_config();
    config.zones.push_back(config.zones.front());
    CHECK(!validate_occupancy_config(config, error) &&
              error.find("exactly one") != std::string::npos,
          "v1 explicitly rejects multiple zones");
    config                       = make_config();
    config.zones.front().polygon = {{0.1f, 0.1f}, {0.2f, 0.2f}, {0.3f, 0.3f}};
    CHECK(!validate_occupancy_config(config, error), "zero-area polygon rejected");
    config                                        = make_config();
    config.zones.front().inside_direction_degrees = std::nanf("");
    CHECK(!validate_occupancy_config(config, error), "non-finite direction rejected");
}

static void test_failed_save_preserves_target() {
    std::printf("test_failed_save_preserves_target\n");
    const fs::path  path = temp_dir() / "preserved.json";
    std::string     error;
    OccupancyConfig config = make_config();
    CHECK(save_occupancy_config(path.string(), config, error), "initial save succeeds");
    const std::string before                       = read_file(path);
    config.zones.front().min_crossing_displacement = 0.25f;

    const AtomicSaveFailurePoint failures[] = {
        AtomicSaveFailurePoint::TempOpen,      AtomicSaveFailurePoint::Write,
        AtomicSaveFailurePoint::FileFsync,     AtomicSaveFailurePoint::Rename,
        AtomicSaveFailurePoint::DirectoryOpen,
    };
    for (AtomicSaveFailurePoint failure : failures) {
        set_occupancy_config_save_failure_for_test(failure);
        CHECK(!save_occupancy_config(path.string(), config, error),
              "injected config I/O failure is reported");
        CHECK(read_file(path) == before,
              "pre-rename config failure preserves same target byte-for-byte");
        CHECK(count_temporary_files(path) == 0, "failed config save cleans temporary file");
    }
    set_occupancy_config_save_failure_for_test(AtomicSaveFailurePoint::None);

    set_occupancy_config_save_failure_for_test(AtomicSaveFailurePoint::DirectoryFsync);
    CHECK(!save_occupancy_config(path.string(), config, error),
          "post-rename config directory fsync failure is reported");
    set_occupancy_config_save_failure_for_test(AtomicSaveFailurePoint::None);
    CHECK(count_temporary_files(path) == 0, "directory fsync failure leaves no temporary config");

    config.zones.push_back(config.zones.front());
    const std::string valid_replacement = read_file(path);
    CHECK(!save_occupancy_config(path.string(), config, error), "invalid replacement fails");
    CHECK(read_file(path) == valid_replacement,
          "validation failure does not clobber valid config target");
}

static void test_line_v2_round_trip_defaults_and_validation() {
    std::printf("test_line_v2_round_trip_defaults_and_validation\n");
    OccupancyConfig cfg;
    cfg.version          = OccupancyConfig::LINE_VERSION;
    cfg.reference_width  = 1920;
    cfg.reference_height = 1080;
    cfg.max_occupancy    = 14;
    CountingLine line;
    line.name                  = "cabin-door";
    line.p1                    = {0.20f, 0.50f};
    line.p2                    = {0.80f, 0.50f};
    line.inside_side           = LineInsideSide::Right;
    line.anchor                = LineAnchor::UpperBody;
    line.hysteresis_margin     = 0.03f;
    line.min_cross_interval_ms = 650.0;
    cfg.lines.push_back(line);

    const fs::path path = temp_dir() / "line-v2.json";
    std::string    error;
    CHECK(save_occupancy_config(path.string(), cfg, error), "save valid line v2 config");

    OccupancyConfig loaded;
    CHECK(load_occupancy_config(path.string(), loaded, error), "load valid line v2 config");
    CHECK(loaded.version == 2 && loaded.is_line_mode() && loaded.lines.size() == 1 &&
              loaded.zones.empty() && loaded.max_occupancy == 14,
          "line v2 mode, max_occupancy, and array round trip");
    const CountingLine& l = loaded.lines.front();
    CHECK(l.name == "cabin-door" && l.inside_side == LineInsideSide::Right &&
              l.anchor == LineAnchor::UpperBody && std::fabs(l.hysteresis_margin - 0.03f) < 1e-5f &&
              std::fabs(l.min_cross_interval_ms - 650.0) < 1e-5,
          "line v2 fields round trip");

    const auto px = line_to_pixels(l, 1000, 500);
    CHECK(px.first == cv::Point(200, 250) && px.second == cv::Point(800, 250),
          "line_to_pixels scales normalized endpoints");
    const PointF n_right = line_inside_normal(l);
    CHECK(std::fabs(n_right.x) < 1e-5f && std::fabs(n_right.y - 1.0f) < 1e-5f,
          "horizontal p1->p2 right normal points downward (+y)");
    CountingLine left_line = l;
    left_line.inside_side  = LineInsideSide::Left;
    const PointF n_left    = line_inside_normal(left_line);
    CHECK(std::fabs(n_left.x) < 1e-5f && std::fabs(n_left.y + 1.0f) < 1e-5f,
          "horizontal p1->p2 left normal points upward (-y)");

    // Optional defaults when omitted in JSON.
    const fs::path defaults_path = temp_dir() / "line-v2-defaults.json";
    write_file(
        defaults_path,
        R"({"version":2,"reference_width":640,"reference_height":480,"lines":[{"name":"door","p1":{"x":0.2,"y":0.5},"p2":{"x":0.8,"y":0.5},"inside_side":"left"}]})");
    OccupancyConfig loaded_def;
    CHECK(load_occupancy_config(defaults_path.string(), loaded_def, error),
          "line v2 optional fields use defaults");
    CHECK(loaded_def.lines.front().anchor == LineAnchor::Center &&
              std::fabs(loaded_def.lines.front().hysteresis_margin - 0.025f) < 1e-5f &&
              std::fabs(loaded_def.lines.front().min_cross_interval_ms - 500.0) < 1e-5,
          "line v2 default anchor=center, margin=0.025, cooldown=500ms");

    // Validation failures.
    OccupancyConfig bad  = cfg;
    bad.lines.front().p2 = bad.lines.front().p1;
    CHECK(!validate_occupancy_config(bad, error), "zero-length line rejected");

    bad                    = cfg;
    bad.lines.front().p1.x = -0.1f;
    CHECK(!validate_occupancy_config(bad, error), "line endpoint outside [0,1] rejected");

    bad                                 = cfg;
    bad.lines.front().hysteresis_margin = 0.30f;
    CHECK(!validate_occupancy_config(bad, error), "hysteresis_margin > 0.25 rejected");

    bad                                     = cfg;
    bad.lines.front().min_cross_interval_ms = -10.0;
    CHECK(!validate_occupancy_config(bad, error), "negative min_cross_interval_ms rejected");

    bad = cfg;
    bad.lines.push_back(bad.lines.front());
    CHECK(!validate_occupancy_config(bad, error), "v2 with multiple lines rejected");

    bad = cfg;
    bad.zones.push_back(make_config().zones.front());
    CHECK(!validate_occupancy_config(bad, error), "v2 mixing zones and lines rejected");

    bad               = cfg;
    bad.max_occupancy = -1;
    CHECK(!validate_occupancy_config(bad, error), "negative max_occupancy rejected");

    bad               = cfg;
    bad.max_occupancy = 1001;
    CHECK(!validate_occupancy_config(bad, error), "max_occupancy > 1000 rejected");

    const fs::path bad_side = temp_dir() / "line-bad-side.json";
    write_file(
        bad_side,
        R"({"version":2,"reference_width":640,"reference_height":480,"lines":[{"name":"d","p1":{"x":0.2,"y":0.5},"p2":{"x":0.8,"y":0.5},"inside_side":"up"}]})");
    CHECK(!load_occupancy_config(bad_side.string(), loaded, error), "invalid inside_side rejected");

    const fs::path bad_anchor = temp_dir() / "line-bad-anchor.json";
    write_file(
        bad_anchor,
        R"({"version":2,"reference_width":640,"reference_height":480,"lines":[{"name":"d","p1":{"x":0.2,"y":0.5},"p2":{"x":0.8,"y":0.5},"inside_side":"right","anchor":"head"}]})");
    CHECK(!load_occupancy_config(bad_anchor.string(), loaded, error), "invalid anchor rejected");
}

int main() {
    test_round_trip_and_pixels();
    test_strict_validation();
    test_failed_save_preserves_target();
    test_line_v2_round_trip_defaults_and_validation();
    fs::remove_all(temp_dir());
    std::printf("\n[test_occupancy_config] %d checks, %d failed\n", checks, failed);
    return failed ? 1 : 0;
}
