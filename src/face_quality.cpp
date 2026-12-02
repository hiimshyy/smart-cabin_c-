#include "face_quality.h"

#include <algorithm>
#include <cmath>
#include <opencv2/imgproc.hpp>

namespace {

float clampf(float v, float lo, float hi) {
    return std::max(lo, std::min(hi, v));
}

float compute_face_sharpness(const cv::Mat& frame, const Detection& det) {
    if (frame.empty()) return 0.0f;

    const float raw_w = det.x2 - det.x1;
    const float raw_h = det.y2 - det.y1;
    if (raw_w < 8.0f || raw_h < 8.0f) return 0.0f;

    // Shrink by 15% inward so background edges around the head do not inflate sharpness.
    const float pad_x = raw_w * 0.15f;
    const float pad_y = raw_h * 0.15f;
    const int   x0    = std::max(0, static_cast<int>(std::floor(det.x1 + pad_x)));
    const int   y0    = std::max(0, static_cast<int>(std::floor(det.y1 + pad_y)));
    const int   x1    = std::min(frame.cols, static_cast<int>(std::ceil(det.x2 - pad_x)));
    const int   y1    = std::min(frame.rows, static_cast<int>(std::ceil(det.y2 - pad_y)));
    if (x1 - x0 < 8 || y1 - y0 < 8) return 0.0f;

    cv::Mat roi = frame(cv::Rect(x0, y0, x1 - x0, y1 - y0));
    cv::Mat gray;
    if (roi.channels() == 3) {
        cv::cvtColor(roi, gray, cv::COLOR_BGR2GRAY);
    } else if (roi.channels() == 4) {
        cv::cvtColor(roi, gray, cv::COLOR_BGRA2GRAY);
    } else {
        gray = roi;
    }

    // Normalize ROI size to 112x112 so Laplacian variance is comparable across face sizes
    // and naturally penalizes tiny upscaled faces.
    cv::Mat norm_gray;
    if (gray.cols != 112 || gray.rows != 112) {
        const int interp = (gray.cols > 112 || gray.rows > 112) ? cv::INTER_AREA : cv::INTER_LINEAR;
        cv::resize(gray, norm_gray, cv::Size(112, 112), 0.0, 0.0, interp);
    } else {
        norm_gray = gray;
    }

    cv::Mat lap;
    cv::Laplacian(norm_gray, lap, CV_32F, 1);
    cv::Scalar mean, stddev;
    cv::meanStdDev(lap, mean, stddev);
    return static_cast<float>(stddev[0] * stddev[0]);
}

} // namespace

FaceQualityResult evaluate_face_quality(const cv::Mat& frame, const Detection& det,
                                        const FaceQualityConfig& cfg) {
    FaceQualityResult out;
    if (frame.empty()) return out;

    const float fw = std::max(0.0f, det.x2 - det.x1);
    const float fh = std::max(0.0f, det.y2 - det.y1);
    out.min_dim_px = std::min(fw, fh);

    if (det.score < cfg.min_det_score || out.min_dim_px < cfg.min_face_px) {
        return out;
    }

    // 5-point landmark pose geometry: left_eye(0,1), right_eye(2,3), nose(4,5),
    // left_mouth(6,7), right_mouth(8,9).
    const float le_x    = det.landmarks[0];
    const float le_y    = det.landmarks[1];
    const float re_x    = det.landmarks[2];
    const float re_y    = det.landmarks[3];
    const float nose_x  = det.landmarks[4];
    const float nose_y  = det.landmarks[5];
    const float lm_x    = det.landmarks[6];
    const float lm_y    = det.landmarks[7];
    const float rm_x    = det.landmarks[8];
    const float rm_y    = det.landmarks[9];

    const float dx_eye    = re_x - le_x;
    const float dy_eye    = re_y - le_y;
    const float inter_eye = std::hypot(dx_eye, dy_eye);
    if (dx_eye <= 0.0f || inter_eye < cfg.min_inter_eye_px) {
        return out;
    }

    out.roll_ratio = std::fabs(dy_eye) / inter_eye;
    if (out.roll_ratio > cfg.max_roll_ratio) {
        return out;
    }

    // Project nose and mouth midpoint onto eye-line coordinate frame (roll-invariant).
    const float ux        = dx_eye / inter_eye;
    const float uy        = dy_eye / inter_eye;
    const float vx        = -uy;
    const float vy        = ux;
    const float mid_eye_x = 0.5f * (le_x + re_x);
    const float mid_eye_y = 0.5f * (le_y + re_y);
    const float mid_m_x   = 0.5f * (lm_x + rm_x);
    const float mid_m_y   = 0.5f * (lm_y + rm_y);

    const float nose_dx = nose_x - mid_eye_x;
    const float nose_dy = nose_y - mid_eye_y;
    out.yaw_ratio       = std::fabs(nose_dx * ux + nose_dy * uy) / inter_eye;
    if (out.yaw_ratio > cfg.max_yaw_ratio) {
        return out;
    }

    const float eye_to_mouth = (mid_m_x - mid_eye_x) * vx + (mid_m_y - mid_eye_y) * vy;
    if (eye_to_mouth < 0.35f * inter_eye) {
        return out;
    }

    const float nose_v = nose_dx * vx + nose_dy * vy;
    out.pitch_ratio    = nose_v / eye_to_mouth;
    if (out.pitch_ratio < cfg.min_pitch_ratio || out.pitch_ratio > cfg.max_pitch_ratio) {
        return out;
    }

    // Blur check runs after cheap geometry checks so rejected faces pay zero pixel cost.
    out.sharpness = compute_face_sharpness(frame, det);
    if (out.sharpness < cfg.min_sharpness) {
        return out;
    }

    const float det_denom   = std::max(0.05f, 0.95f - cfg.min_det_score);
    const float size_denom  = std::max(1.0f, cfg.ideal_face_px - cfg.min_face_px);
    const float sharp_denom = std::max(1.0f, cfg.ideal_sharpness - cfg.min_sharpness);
    const float det_s       = clampf((det.score - cfg.min_det_score) / det_denom, 0.30f, 1.0f);
    const float size_s      = clampf((out.min_dim_px - cfg.min_face_px) / size_denom, 0.25f, 1.0f);
    const float sharp_s = clampf((out.sharpness - cfg.min_sharpness) / sharp_denom, 0.25f, 1.0f);
    const float yaw_s   = clampf(1.0f - out.yaw_ratio / 0.50f, 0.25f, 1.0f);
    const float roll_s  = clampf(1.0f - out.roll_ratio / 0.50f, 0.25f, 1.0f);
    const float pitch_dev = std::fabs(out.pitch_ratio - 0.50f);
    const float pitch_s   = clampf(1.0f - pitch_dev / 0.45f, 0.25f, 1.0f);
    const float pose_s    = clampf(0.45f * yaw_s + 0.25f * roll_s + 0.30f * pitch_s, 0.25f, 1.0f);

    out.accepted = true;
    out.quality =
        clampf(0.30f * det_s + 0.25f * size_s + 0.25f * sharp_s + 0.20f * pose_s, 0.0f, 1.0f);
    return out;
}

cv::Mat extract_portrait_crop(const cv::Mat& frame, const Detection& det, int max_side,
                              float scale) {
    if (frame.empty() || max_side <= 0) return {};

    const float fw = det.x2 - det.x1;
    const float fh = det.y2 - det.y1;
    if (fw <= 1.0f || fh <= 1.0f) return {};

    // Center slightly higher than bbox center to include hair/forehead naturally.
    const float cx   = 0.5f * (det.x1 + det.x2);
    const float cy   = 0.5f * (det.y1 + det.y2) - 0.10f * fh;
    const float side = std::max(fw, fh) * std::max(1.0f, scale);
    const float half = 0.5f * side;

    const int x0 = std::max(0, static_cast<int>(std::floor(cx - half)));
    const int y0 = std::max(0, static_cast<int>(std::floor(cy - half)));
    const int x1 = std::min(frame.cols, static_cast<int>(std::ceil(cx + half)));
    const int y1 = std::min(frame.rows, static_cast<int>(std::ceil(cy + half)));
    if (x1 - x0 < 2 || y1 - y0 < 2) return {};

    cv::Mat roi = frame(cv::Rect(x0, y0, x1 - x0, y1 - y0));
    if (roi.cols > max_side || roi.rows > max_side) {
        const float ratio =
            static_cast<float>(max_side) / static_cast<float>(std::max(roi.cols, roi.rows));
        const int dst_w = std::max(1, static_cast<int>(std::lround(roi.cols * ratio)));
        const int dst_h = std::max(1, static_cast<int>(std::lround(roi.rows * ratio)));
        cv::Mat   resized;
        cv::resize(roi, resized, cv::Size(dst_w, dst_h), 0.0, 0.0, cv::INTER_AREA);
        return resized;
    }
    return roi.clone();
}
