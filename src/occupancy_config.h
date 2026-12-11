#pragma once

#include "atomic_save_test.h"

#include <opencv2/core.hpp>

#include <cmath>
#include <string>
#include <utility>
#include <vector>

struct PointF {
    float x = 0.0f;
    float y = 0.0f;
};

struct CountingZone {
    std::string         name;
    std::vector<PointF> polygon;                          // normalized [0, 1]
    float               inside_direction_degrees  = 0.0f; // vector pointing into the cabin
    float               min_crossing_displacement = 0.0f; // normalized; abort if not met
};

enum class LineInsideSide { Left, Right };

enum class LineAnchor { BottomCenter, Center, UpperBody };

struct CountingLine {
    std::string    name;
    PointF         p1{0.0f, 0.0f}; // normalized [0, 1]
    PointF         p2{0.0f, 0.0f}; // normalized [0, 1]
    LineInsideSide inside_side           = LineInsideSide::Right;
    LineAnchor     anchor                = LineAnchor::Center;
    float          hysteresis_margin     = 0.025f; // normalized perpendicular deadband [0, 0.25]
    double         min_cross_interval_ms = 500.0;  // per-track cooldown between crossings
};

struct OccupancyConfig {
    static constexpr int ZONE_VERSION    = 1;
    static constexpr int LINE_VERSION    = 2;
    static constexpr int CURRENT_VERSION = ZONE_VERSION;

    int                       version          = CURRENT_VERSION;
    int                       reference_width  = 640;
    int                       reference_height = 480;
    int                       max_occupancy    = 0; // 0 = unlimited; > 0 clamps count to [0, max]
    std::vector<CountingZone> zones;
    std::vector<CountingLine> lines;

    bool is_line_mode() const {
        return version == LINE_VERSION;
    }
};

const char* line_inside_side_name(LineInsideSide side);
bool        parse_line_inside_side(const std::string& text, LineInsideSide& out);
const char* line_anchor_name(LineAnchor anchor);
bool        parse_line_anchor(const std::string& text, LineAnchor& out);

inline PointF line_inside_normal(const CountingLine& line) {
    const float dx  = line.p2.x - line.p1.x;
    const float dy  = line.p2.y - line.p1.y;
    const float len = std::hypot(dx, dy);
    if (len <= 1e-9f) return PointF{0.0f, 1.0f};
    const float ux = dx / len;
    const float uy = dy / len;
    // Screen coordinates (+x right, +y down): looking from p1 toward p2,
    // left is (uy, -ux) and right is (-uy, ux).
    if (line.inside_side == LineInsideSide::Left) {
        return PointF{uy, -ux};
    }
    return PointF{-uy, ux};
}

bool load_occupancy_config(const std::string& path, OccupancyConfig& out, std::string& error);
bool save_occupancy_config(const std::string& path, const OccupancyConfig& cfg, std::string& error);
bool validate_occupancy_config(const OccupancyConfig& cfg, std::string& error);
void set_occupancy_config_save_failure_for_test(AtomicSaveFailurePoint point);

// Convert a normalized zone polygon to pixel coordinates for the current frame size.
std::vector<cv::Point> zone_to_pixels(const CountingZone& zone, int frame_w, int frame_h);

// Convert normalized counting-line endpoints to pixel coordinates for the current frame size.
std::pair<cv::Point, cv::Point> line_to_pixels(const CountingLine& line, int frame_w, int frame_h);
