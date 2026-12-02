#pragma once

#include "detection.h"

#include <opencv2/core.hpp>

struct FaceQualityConfig {
    float min_face_px      = 60.0f;
    float ideal_face_px    = 160.0f;
    float min_sharpness    = 60.0f;
    float ideal_sharpness  = 400.0f;
    float min_inter_eye_px = 20.0f;
    float max_yaw_ratio    = 0.35f;
    float max_roll_ratio   = 0.30f;
    float min_pitch_ratio  = 0.15f;
    float max_pitch_ratio  = 0.85f;
    float min_det_score    = 0.50f;
};

struct FaceQualityResult {
    bool  accepted    = false;
    float quality     = 0.0f;
    float min_dim_px  = 0.0f;
    float sharpness   = 0.0f;
    float yaw_ratio   = 1.0f;
    float roll_ratio  = 1.0f;
    float pitch_ratio = 0.5f;
};

// Evaluate whether a detected face in `frame` is sharp, large, and frontal enough
// for visitor embedding/photo capture. Returns accepted=true and a composite score
// in [0, 1] when all Tier-1 hard gates pass.
FaceQualityResult evaluate_face_quality(const cv::Mat& frame, const Detection& det,
                                        const FaceQualityConfig& cfg = {});

// Extract a padded head-and-shoulders portrait crop from the original frame around
// `det`. Downscales cleanly (INTER_AREA) only when larger than `max_side`; never
// artificially upscales small crops.
cv::Mat extract_portrait_crop(const cv::Mat& frame, const Detection& det, int max_side = 256,
                              float scale = 1.85f);
