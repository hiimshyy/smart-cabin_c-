#include "overlay.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include <opencv2/imgproc.hpp>

namespace {

std::string format_floor_tag(int home_floor, int secondary_floor) {
    auto fmt = [](int floor) -> std::string {
        return floor == 0 ? std::string("B") : std::to_string(floor);
    };
    if (home_floor >= 0 && secondary_floor >= 0) {
        return "F" + fmt(home_floor) + "/" + fmt(secondary_floor);
    }
    if (home_floor >= 0) return "F" + fmt(home_floor);
    if (secondary_floor >= 0) return "F?/" + fmt(secondary_floor);
    return "F?";
}

} // namespace

// Moved verbatim from main.cpp (spec main-cpp-refactor). UiScale::compute is a
// pure numeric function; the two overlay branches and the HUD bar keep every
// cv:: call, color, thickness, font scale, and label snprintf format
// byte-for-byte identical to the Baseline.

UiScale UiScale::compute(int frame_h, float override_val) {
    UiScale u;
    // override_val > 0 forces that exact scale; 0 = auto by frame height
    u.scale      = (override_val > 0.0f) ? override_val : std::max(1.0f, frame_h / 480.0f);
    u.line_thick = std::max(1, (int)std::round(2.0f * u.scale));
    u.line_thin  = std::max(1, (int)std::round(1.0f * u.scale));
    u.text_thick = std::max(1, (int)std::round(1.5f * u.scale));
    u.text_thin  = std::max(1, (int)std::round(1.0f * u.scale));
    u.font_label = 0.6f * u.scale;
    u.font_hud   = 0.5f * u.scale;
    u.hud_h      = (int)std::round(32.0f * u.scale);
    u.hud_pad_x  = (int)std::round(6.0f * u.scale);
    u.hud_text_y = (int)std::round(20.0f * u.scale);
    u.landmark_r = std::max(1, (int)std::round(2.0f * u.scale));
    return u;
}

void draw_tracker_overlay(cv::Mat& frame, const std::vector<TrackView>& tracks,
                          const std::vector<Detection>&      faces,
                          const std::map<int64_t, Resident>& resident_by_id, const UiScale& ui,
                          bool use_resident_db) {
    for (const TrackView& t : tracks) {
        const bool known = t.identity.resident_id >= 0 && t.identity.latched;
        cv::Scalar color = t.state == ByteTrackState::Lost
                               ? cv::Scalar(140, 140, 140)  // stale predicted box
                           : known ? cv::Scalar(0, 255, 0)  // green
                                   : cv::Scalar(0, 0, 255); // red = unknown

        cv::rectangle(frame, cv::Point(cvRound(t.box.x1), cvRound(t.box.y1)),
                      cv::Point(cvRound(t.box.x2), cvRound(t.box.y2)), color, ui.line_thick);
        char lbl[128];
        if (known) {
            // In resident-db mode, append the home floor (or a marker
            // when unregistered) so the operator sees the destination.
            if (use_resident_db) {
                int  hf  = HOME_FLOOR_UNSET;
                int  sf  = SECONDARY_FLOOR_UNSET;
                auto rit = resident_by_id.find(t.identity.resident_id);
                if (rit != resident_by_id.end()) {
                    hf = rit->second.home_floor;
                    sf = rit->second.secondary_floor;
                }
                const std::string tag = format_floor_tag(hf, sf);
                std::snprintf(lbl, sizeof(lbl), "#%d %s %.2f %s", t.id,
                              t.identity.display_name.c_str(), t.identity.similarity, tag.c_str());
            } else {
                std::snprintf(lbl, sizeof(lbl), "#%d %s %.2f", t.id,
                              t.identity.display_name.c_str(), t.identity.similarity);
            }
        } else {
            std::snprintf(lbl, sizeof(lbl), "#%d unknown", t.id);
        }
        cv::putText(
            frame, lbl,
            cv::Point(cvRound(t.box.x1), cvRound(t.box.y1) - std::max(4, (int)(6 * ui.scale))),
            cv::FONT_HERSHEY_SIMPLEX, ui.font_label, color, ui.text_thick);
    }
    // Draw face bbox (small, thin) to visualize face detection quality
    for (const auto& fd : faces) {
        cv::rectangle(frame, cv::Point(cvRound(fd.x1), cvRound(fd.y1)),
                      cv::Point(cvRound(fd.x2), cvRound(fd.y2)), cv::Scalar(255, 255, 0),
                      ui.line_thin); // cyan
        for (int k = 0; k < 5; ++k) {
            cv::circle(frame,
                       cv::Point(cvRound(fd.landmarks[k * 2]), cvRound(fd.landmarks[k * 2 + 1])),
                       std::max(1, ui.landmark_r / 2), cv::Scalar(255, 255, 0), -1);
        }
    }
}

void draw_scrfd_overlay(cv::Mat& frame, const std::vector<Detection>& faces,
                        const std::vector<FaceLabel>&      face_labels,
                        const std::map<int64_t, Resident>& resident_by_id, const UiScale& ui,
                        bool recog_enabled, bool use_resident_db) {
    // SCRFD-only fallback: draw face bboxes with name
    for (size_t f = 0; f < faces.size(); ++f) {
        const auto& fd         = faces[f];
        const auto& L          = face_labels[f];
        bool        is_unknown = recog_enabled && L.name == "unknown";
        cv::Scalar  color      = is_unknown ? cv::Scalar(0, 0, 255) : cv::Scalar(0, 255, 0);
        cv::rectangle(frame, cv::Point(cvRound(fd.x1), cvRound(fd.y1)),
                      cv::Point(cvRound(fd.x2), cvRound(fd.y2)), color, ui.line_thick);
        char lbl[128];
        if (recog_enabled && !L.name.empty()) {
            // resident-db mode: append home floor for the matched person.
            if (use_resident_db && L.resident_id >= 0) {
                auto rit = resident_by_id.find(L.resident_id);
                int  hf = (rit != resident_by_id.end()) ? rit->second.home_floor : HOME_FLOOR_UNSET;
                int  sf = (rit != resident_by_id.end()) ? rit->second.secondary_floor
                                                        : SECONDARY_FLOOR_UNSET;
                const std::string tag = format_floor_tag(hf, sf);
                std::snprintf(lbl, sizeof(lbl), "%s %.2f %s", L.name.c_str(), L.sim, tag.c_str());
            } else {
                std::snprintf(lbl, sizeof(lbl), "%s %.2f", L.name.c_str(), L.sim);
            }
        } else {
            std::snprintf(lbl, sizeof(lbl), "%.0f%%", fd.score * 100.0f);
        }
        cv::putText(frame, lbl,
                    cv::Point(cvRound(fd.x1), cvRound(fd.y1) - std::max(4, (int)(6 * ui.scale))),
                    cv::FONT_HERSHEY_SIMPLEX, ui.font_label, color, ui.text_thick);
        static const cv::Scalar lm_colors[5] = {
            {0, 0, 255}, {0, 255, 255}, {255, 0, 255}, {0, 255, 0}, {255, 0, 0}};
        for (int k = 0; k < 5; ++k) {
            cv::circle(frame,
                       cv::Point(cvRound(fd.landmarks[k * 2]), cvRound(fd.landmarks[k * 2 + 1])),
                       ui.landmark_r, lm_colors[k], -1);
        }
    }
}

void draw_hud(cv::Mat& frame, const char* hud_text, const UiScale& ui) {
    {
        cv::Rect bg_rect(0, 0, frame.cols, ui.hud_h);
        cv::Mat  bg_roi = frame(bg_rect);
        cv::Mat  bg_layer(bg_roi.size(), bg_roi.type(), cv::Scalar(40, 40, 40));
        cv::addWeighted(bg_layer, 0.55, bg_roi, 0.45, 0, bg_roi);
    }
    cv::putText(frame, hud_text, cv::Point(ui.hud_pad_x, ui.hud_text_y), cv::FONT_HERSHEY_SIMPLEX,
                ui.font_hud, cv::Scalar(0, 255, 0), ui.text_thin);
}

void append_occupancy_hud(char* hud, std::size_t capacity, bool enabled, int count,
                          bool uncertain) {
    if (!enabled || !hud || capacity == 0) return;
    const std::size_t length = std::strlen(hud);
    if (length >= capacity) return;
    std::snprintf(hud + length, capacity - length, " | OCC %d%s", count, uncertain ? "?" : "");
}

void draw_counting_zones(cv::Mat& frame, const OccupancyConfig& config, int frame_w, int frame_h,
                         const UiScale& ui) {
    const cv::Scalar zone_color(0, 200, 255); // orange-ish
    const cv::Scalar arrow_color(0, 255, 0);  // green
    const float      arrow_len_px = 60.0f * ui.scale;

    if (config.is_line_mode()) {
        const cv::Scalar inside_band_color(80, 220, 120);
        const cv::Scalar outside_band_color(80, 140, 255);
        for (const CountingLine& line : config.lines) {
            const auto   pts    = line_to_pixels(line, frame_w, frame_h);
            const PointF normal = line_inside_normal(line);
            const float  margin = line.hysteresis_margin;

            if (margin > 1e-5f) {
                const auto to_px = [&](float nx, float ny) {
                    return cv::Point(
                        static_cast<int>(std::round(nx * static_cast<float>(frame_w))),
                        static_cast<int>(std::round(ny * static_cast<float>(frame_h))));
                };
                const cv::Point in_p1 =
                    to_px(line.p1.x + normal.x * margin, line.p1.y + normal.y * margin);
                const cv::Point in_p2 =
                    to_px(line.p2.x + normal.x * margin, line.p2.y + normal.y * margin);
                const cv::Point out_p1 =
                    to_px(line.p1.x - normal.x * margin, line.p1.y - normal.y * margin);
                const cv::Point out_p2 =
                    to_px(line.p2.x - normal.x * margin, line.p2.y - normal.y * margin);

                cv::Mat                             overlay = frame.clone();
                std::vector<std::vector<cv::Point>> band    = {{out_p1, out_p2, in_p2, in_p1}};
                cv::fillPoly(overlay, band, zone_color, cv::LINE_AA);
                cv::addWeighted(overlay, 0.14, frame, 0.86, 0, frame);

                const int thin = std::max(1, ui.line_thin);
                cv::line(frame, in_p1, in_p2, inside_band_color, thin, cv::LINE_AA);
                cv::line(frame, out_p1, out_p2, outside_band_color, thin, cv::LINE_AA);
            }

            const int main_thick = std::max(2, ui.line_thick);
            cv::line(frame, pts.first, pts.second, zone_color, main_thick, cv::LINE_AA);
            const int end_r = std::max(3, ui.landmark_r + 1);
            cv::circle(frame, pts.first, end_r, zone_color, -1, cv::LINE_AA);
            cv::circle(frame, pts.second, end_r, zone_color, -1, cv::LINE_AA);

            const cv::Point mid((pts.first.x + pts.second.x) / 2, (pts.first.y + pts.second.y) / 2);
            // Scale arrow length in pixel space along the normalized inside normal.
            const float n_px_x    = normal.x * static_cast<float>(frame_w);
            const float n_px_y    = normal.y * static_cast<float>(frame_h);
            const float n_len     = std::hypot(n_px_x, n_px_y);
            cv::Point   arrow_end = mid;
            if (n_len > 1e-6f) {
                arrow_end.x += static_cast<int>(std::round((n_px_x / n_len) * arrow_len_px));
                arrow_end.y += static_cast<int>(std::round((n_px_y / n_len) * arrow_len_px));
            }
            cv::arrowedLine(frame, mid, arrow_end, arrow_color, std::max(2, ui.line_thin),
                            cv::LINE_AA, 0, 0.25);

            char label[128];
            std::snprintf(label, sizeof(label), "%s [%s]", line.name.c_str(),
                          line_anchor_name(line.anchor));
            cv::putText(frame, label, cv::Point(mid.x + 6, mid.y - 6), cv::FONT_HERSHEY_SIMPLEX,
                        ui.font_label, zone_color, ui.text_thin);
            cv::putText(frame, "IN", cv::Point(arrow_end.x + 4, arrow_end.y + 4),
                        cv::FONT_HERSHEY_SIMPLEX, ui.font_hud, arrow_color, ui.text_thin);
        }
        return;
    }

    for (const CountingZone& zone : config.zones) {
        std::vector<cv::Point> px = zone_to_pixels(zone, frame_w, frame_h);
        if (px.empty()) continue;

        // Translucent fill.
        cv::Mat                             overlay = frame.clone();
        std::vector<std::vector<cv::Point>> polys   = {px};
        cv::fillPoly(overlay, polys, cv::Scalar(0, 200, 255), cv::LINE_AA);
        cv::addWeighted(overlay, 0.20, frame, 0.80, 0, frame);

        // Boundary.
        cv::polylines(frame, polys, true, zone_color, std::max(1, ui.line_thin), cv::LINE_AA);

        // Direction arrow from centroid.
        cv::Point centroid(0, 0);
        for (const cv::Point& p : px)
            centroid += p;
        centroid.x /= static_cast<int>(px.size());
        centroid.y /= static_cast<int>(px.size());

        const float rad = zone.inside_direction_degrees * static_cast<float>(M_PI) / 180.0f;
        cv::Point   end(static_cast<int>(centroid.x + std::cos(rad) * arrow_len_px),
                        static_cast<int>(centroid.y + std::sin(rad) * arrow_len_px));
        cv::arrowedLine(frame, centroid, end, arrow_color, std::max(1, ui.line_thin), cv::LINE_AA,
                        0, 0.25);

        // Zone name near centroid.
        cv::putText(frame, zone.name.c_str(), cv::Point(centroid.x + 5, centroid.y - 5),
                    cv::FONT_HERSHEY_SIMPLEX, ui.font_label, zone_color, ui.text_thin);
    }
}

void draw_counting_anchors(cv::Mat& frame, const OccupancyConfig& config,
                           const std::vector<TrackView>& tracks, int /*frame_w*/, int /*frame_h*/,
                           const UiScale&                ui) {
    if (!config.is_line_mode() || config.lines.empty()) return;
    const LineAnchor anchor = config.lines.front().anchor;
    const int        radius = std::max(4, ui.landmark_r + 2);
    for (const TrackView& t : tracks) {
        if (t.state != ByteTrackState::Tracked || t.predicted_only) continue;
        const float cx = (t.box.x1 + t.box.x2) * 0.5f;
        float       py = t.box.y2;
        if (anchor == LineAnchor::Center) {
            py = (t.box.y1 + t.box.y2) * 0.5f;
        } else if (anchor == LineAnchor::UpperBody) {
            py = t.box.y1 + (t.box.y2 - t.box.y1) * 0.35f;
        }
        const cv::Point pt(cvRound(cx), cvRound(py));
        cv::circle(frame, pt, radius + 1, cv::Scalar(0, 0, 0), -1, cv::LINE_AA);
        cv::circle(frame, pt, radius, cv::Scalar(255, 255, 0), -1, cv::LINE_AA);
    }
}
