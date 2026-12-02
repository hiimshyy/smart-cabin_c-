#include <cmath>
#include <cstdio>
#include <opencv2/core.hpp>
#include <opencv2/imgproc.hpp>

#include "face_quality.h"

namespace {

int checks = 0;
int failed = 0;

#define CHECK(c, m)                                                                                \
    do {                                                                                           \
        ++checks;                                                                                  \
        if (!(c)) {                                                                                \
            ++failed;                                                                              \
            std::printf("  FAIL: %s (line %d)\n", m, __LINE__);                                    \
        }                                                                                          \
    } while (0)

cv::Mat make_sharp_frame(int w = 640, int h = 480) {
    cv::Mat img(h, w, CV_8UC3, cv::Scalar(120, 120, 120));
    // Draw a crisp high-contrast checkerboard pattern over the central region.
    for (int y = 0; y < h; y += 8) {
        for (int x = 0; x < w; x += 8) {
            if (((x / 8) + (y / 8)) % 2 == 0) {
                cv::rectangle(img, cv::Rect(x, y, 8, 8), cv::Scalar(230, 230, 230), cv::FILLED);
            } else {
                cv::rectangle(img, cv::Rect(x, y, 8, 8), cv::Scalar(30, 30, 30), cv::FILLED);
            }
        }
    }
    return img;
}

Detection make_frontal_det(float x1, float y1, float side, float score = 0.90f) {
    Detection d{};
    d.x1    = x1;
    d.y1    = y1;
    d.x2    = x1 + side;
    d.y2    = y1 + side;
    d.score = score;
    // Canonical frontal 5-point layout inside bbox.
    d.landmarks[0] = x1 + 0.32f * side;
    d.landmarks[1] = y1 + 0.38f * side; // left eye
    d.landmarks[2] = x1 + 0.68f * side;
    d.landmarks[3] = y1 + 0.38f * side; // right eye
    d.landmarks[4] = x1 + 0.50f * side;
    d.landmarks[5] = y1 + 0.58f * side; // nose
    d.landmarks[6] = x1 + 0.36f * side;
    d.landmarks[7] = y1 + 0.78f * side; // left mouth
    d.landmarks[8] = x1 + 0.64f * side;
    d.landmarks[9] = y1 + 0.78f * side; // right mouth
    return d;
}

} // namespace

int main() {
    const cv::Mat sharp_img = make_sharp_frame(640, 480);
    cv::Mat       blurry_img;
    cv::GaussianBlur(sharp_img, blurry_img, cv::Size(25, 25), 10.0);

    // 1. Sharp frontal face >= 100px is accepted with high quality.
    {
        const Detection d  = make_frontal_det(200.0f, 120.0f, 140.0f, 0.92f);
        const auto      fq = evaluate_face_quality(sharp_img, d);
        CHECK(fq.accepted, "sharp 140px frontal face is accepted");
        CHECK(fq.quality > 0.70f, "sharp 140px frontal face scores > 0.70");
        CHECK(fq.sharpness > 200.0f, "sharp face has high Laplacian variance");
        CHECK(fq.yaw_ratio < 0.05f && fq.roll_ratio < 0.05f, "frontal pose has near-zero yaw/roll");
    }

    // 2. Heavily blurred face of the exact same size/pose is rejected.
    {
        const Detection d  = make_frontal_det(200.0f, 120.0f, 140.0f, 0.92f);
        const auto      fq = evaluate_face_quality(blurry_img, d);
        CHECK(!fq.accepted, "heavily blurred face is rejected");
        CHECK(fq.sharpness < 60.0f, "blurred face sharpness falls below gate");
    }

    // 3. Small face (< 60px) is rejected.
    {
        const Detection d  = make_frontal_det(200.0f, 120.0f, 45.0f, 0.95f);
        const auto      fq = evaluate_face_quality(sharp_img, d);
        CHECK(!fq.accepted, "45px face is rejected by min_face_px gate");
    }

    // 4. Severe profile (yaw > 0.35) is rejected.
    {
        Detection d    = make_frontal_det(200.0f, 120.0f, 120.0f, 0.92f);
        d.landmarks[4] = d.x1 + 0.75f * 120.0f; // shift nose hard to the right
        const auto fq  = evaluate_face_quality(sharp_img, d);
        CHECK(!fq.accepted && fq.yaw_ratio > 0.35f, "strong side-profile yaw is rejected");
    }

    // 5. Severe head tilt (roll > 0.30) is rejected.
    {
        Detection d    = make_frontal_det(200.0f, 120.0f, 120.0f, 0.92f);
        d.landmarks[3] = d.landmarks[1] + 25.0f; // tilt right eye sharply down
        const auto fq  = evaluate_face_quality(sharp_img, d);
        CHECK(!fq.accepted && fq.roll_ratio > 0.30f, "strong roll tilt is rejected");
    }

    // 6. Extreme pitch (looking far down) is rejected.
    {
        Detection d    = make_frontal_det(200.0f, 120.0f, 120.0f, 0.92f);
        d.landmarks[5] = d.landmarks[7] + 5.0f; // nose below mouth line
        const auto fq  = evaluate_face_quality(sharp_img, d);
        CHECK(!fq.accepted && fq.pitch_ratio > 0.85f, "extreme downward pitch is rejected");
    }

    // 7. Portrait crop: downscales cleanly when > 256px, never upscales when <= 256px.
    {
        const Detection large_det = make_frontal_det(150.0f, 100.0f, 220.0f);
        const cv::Mat   crop_lg   = extract_portrait_crop(sharp_img, large_det, 256, 1.85f);
        CHECK(!crop_lg.empty(), "large portrait crop is non-empty");
        CHECK(std::max(crop_lg.cols, crop_lg.rows) == 256,
              "large portrait crop is capped at 256px");

        const Detection med_det = make_frontal_det(250.0f, 180.0f, 90.0f);
        const cv::Mat   crop_md = extract_portrait_crop(sharp_img, med_det, 256, 1.85f);
        CHECK(!crop_md.empty(), "medium portrait crop is non-empty");
        CHECK(crop_md.cols <= 180 && crop_md.rows <= 180,
              "medium portrait crop is NOT artificially upscaled");

        // Face right at the top-left border must clamp cleanly without crashing.
        const Detection edge_det = make_frontal_det(0.0f, 0.0f, 80.0f);
        const cv::Mat   crop_ed  = extract_portrait_crop(sharp_img, edge_det, 256, 1.85f);
        CHECK(!crop_ed.empty() && crop_ed.cols <= 256 && crop_ed.rows <= 256,
              "border face portrait crop clamps safely within image bounds");
    }

    std::printf("\n[test_face_quality] %d checks, %d failed\n", checks, failed);
    return failed ? 1 : 0;
}
