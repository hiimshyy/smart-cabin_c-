#include "overlay.h"

#include <cstdio>
#include <cstring>

#include <opencv2/imgproc.hpp>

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

static OccupancyConfig make_config() {
    OccupancyConfig config;
    CountingZone    zone;
    zone.name    = "door";
    zone.polygon = {{0.25f, 0.25f}, {0.75f, 0.25f}, {0.75f, 0.75f}, {0.25f, 0.75f}};
    zone.inside_direction_degrees  = 90.0f;
    zone.min_crossing_displacement = 0.05f;
    config.zones.push_back(zone);
    return config;
}

int main() {
    UiScale       ui = UiScale::compute(200, 1.0f);
    cv::Mat       frame(200, 200, CV_8UC3, cv::Scalar(0, 0, 0));
    const cv::Mat original = frame.clone();
    draw_counting_zones(frame, OccupancyConfig{}, frame.cols, frame.rows, ui);
    CHECK(cv::norm(frame, original, cv::NORM_INF) == 0.0,
          "disabled/empty zone config does not alter preview");
    draw_counting_zones(frame, make_config(), frame.cols, frame.rows, ui);
    CHECK(cv::norm(frame, original, cv::NORM_INF) > 0.0, "enabled counting zone is drawn");

    // Line mode (v2) draws counting line, hysteresis band, arrow, and track anchors.
    OccupancyConfig line_cfg;
    line_cfg.version = OccupancyConfig::LINE_VERSION;
    CountingLine line;
    line.name              = "door-line";
    line.p1                = {0.2f, 0.5f};
    line.p2                = {0.8f, 0.5f};
    line.inside_side       = LineInsideSide::Right;
    line.anchor            = LineAnchor::Center;
    line.hysteresis_margin = 0.03f;
    line_cfg.lines.push_back(line);

    cv::Mat line_frame = original.clone();
    draw_counting_zones(line_frame, line_cfg, line_frame.cols, line_frame.rows, ui);
    CHECK(cv::norm(line_frame, original, cv::NORM_INF) > 0.0, "enabled counting line is drawn");

    cv::Mat   anchor_frame = original.clone();
    TrackView tv;
    tv.id    = 1;
    tv.state = ByteTrackState::Tracked;
    tv.box   = {60.0f, 40.0f, 140.0f, 160.0f};
    draw_counting_anchors(anchor_frame, line_cfg, {tv}, anchor_frame.cols, anchor_frame.rows, ui);
    CHECK(cv::norm(anchor_frame, original, cv::NORM_INF) > 0.0, "line mode draws track anchor dot");

    char hud[64] = "FPS 10.0";
    append_occupancy_hud(hud, sizeof(hud), false, 4, true);
    CHECK(std::strstr(hud, "OCC") == nullptr, "disabled HUD omits occupancy");
    append_occupancy_hud(hud, sizeof(hud), true, 4, true);
    CHECK(std::strstr(hud, "OCC 4?") != nullptr, "enabled HUD shows count and uncertainty");

    std::printf("\n[test_overlay] %d checks, %d failed\n", checks, failed);
    return failed ? 1 : 0;
}
