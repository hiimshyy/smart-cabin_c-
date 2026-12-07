#include "animal_snapshot_writer.h"

#include <opencv2/core.hpp>
#include <opencv2/imgcodecs.hpp>

#include <cstdio>
#include <cstdlib>
#include <dirent.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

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

void find_jpgs(const std::string& dir, std::vector<std::string>& out) {
    DIR* d = ::opendir(dir.c_str());
    if (!d) return;
    while (dirent* ent = ::readdir(d)) {
        const std::string name = ent->d_name;
        if (name == "." || name == "..") continue;
        std::string full = dir;
        full += '/';
        full += name;
        struct stat st {};
        if (::stat(full.c_str(), &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            find_jpgs(full, out);
        } else if (S_ISREG(st.st_mode) && full.size() > 4 &&
                   full.substr(full.size() - 4) == ".jpg") {
            out.push_back(full);
        }
    }
    ::closedir(d);
}

// A pixel of the "person" marker (pure green) that must never reach the disk.
bool has_marker_pixel(const cv::Mat& img) {
    for (int y = 0; y < img.rows; ++y) {
        for (int x = 0; x < img.cols; ++x) {
            const cv::Vec3b p = img.at<cv::Vec3b>(y, x);
            if (p[1] > 200 && p[0] < 80 && p[2] < 80) return true;
        }
    }
    return false;
}

// QA re-review P0 (anh Sy 07/12: no image of people is stored): the file is the animal crop,
// never the whole frame.
void test_snapshot_is_only_the_animal_crop() {
    std::printf("test_snapshot_is_only_the_animal_crop\n");
    const AnimalDet dog{40.0f, 60.0f, 120.0f, 160.0f, 0.9f, YoloDecoder::kCocoDog};

    CHECK(animal_snapshot_allowed(0, 0), "no person, no track: a snapshot may be taken");
    CHECK(!animal_snapshot_allowed(1, 0), "a person detected in this run: no snapshot");
    CHECK(!animal_snapshot_allowed(0, 1), "a live or just-lost track: no snapshot");
    CHECK(!animal_snapshot_allowed(2, 3), "people with the pet: no snapshot");

    // The geometry first (pure function).
    cv::Rect r = animal_snapshot_crop_rect(320, 240, {dog}, 0.15);
    CHECK(r.x == 28 && r.y == 45 && r.width == 104 && r.height == 130,
          "crop = box grown by 15% of its size on every side");
    r = animal_snapshot_crop_rect(320, 240, {dog}, 0.0);
    CHECK(r == cv::Rect(40, 60, 80, 100), "margin 0 = the tight box");
    r = animal_snapshot_crop_rect(100, 100, {AnimalDet{-30.0f, -30.0f, 400.0f, 400.0f, 0.9f, 16}}, 0.5);
    CHECK(r == cv::Rect(0, 0, 100, 100), "the crop never leaves the frame");
    r = animal_snapshot_crop_rect(320, 240, {dog, AnimalDet{200.0f, 20.0f, 240.0f, 50.0f, 0.8f, 15}}, 0.0);
    CHECK(r == cv::Rect(40, 20, 200, 140), "two animals: the union of their boxes");
    CHECK(animal_snapshot_crop_rect(320, 240, {}, 0.15).empty(), "no animal, no crop");
    CHECK(animal_snapshot_crop_rect(320, 240, {AnimalDet{50.0f, 50.0f, 50.0f, 90.0f, 0.9f, 16}}, 0.15).empty(),
          "a degenerate box is not a crop");
    CHECK(animal_snapshot_crop_rect(0, 0, {dog}, 0.15).empty(), "an empty frame has no crop");

    // Then the file: a "person" (green block) elsewhere in the frame must not be in it.
    const std::string base_dir = "/tmp/scabin_tests/animal_crop_" + std::to_string(::getpid());
    AnimalSnapshotWriterConfig cfg;
    cfg.output_dir  = base_dir;
    cfg.crop_margin = 0.15;
    AnimalSnapshotWriter writer(cfg);
    writer.start();
    cv::Mat frame(240, 320, CV_8UC3, cv::Scalar(40, 80, 120));
    frame(cv::Rect(220, 20, 80, 180)).setTo(cv::Scalar(0, 255, 0)); // the person marker
    CHECK(has_marker_pixel(frame), "setup: the full frame contains the marker");
    writer.enqueue(frame, {dog}, 2, "dog", 0.9f);
    writer.enqueue(frame, {}, 2, "dog", 0.9f); // nothing to crop to: nothing is saved
    writer.close();
    CHECK(writer.saved_count() == 1, "one snapshot saved, the one without a box is refused");
    std::vector<std::string> jpgs;
    find_jpgs(base_dir, jpgs);
    CHECK(jpgs.size() == 1, "one file on disk");
    if (!jpgs.empty()) {
        const cv::Mat saved = cv::imread(jpgs[0]);
        CHECK(!saved.empty() && saved.cols == 104 && saved.rows == 130,
              "the saved image has the size of the crop, not of the frame");
        CHECK(!saved.empty() && !has_marker_pixel(saved), "QA: no person pixel in the saved file");
    }
    const std::string rm_cmd = "rm -rf '" + base_dir + "'";
    std::system(rm_cmd.c_str());
}

} // namespace

int main() {
    test_snapshot_is_only_the_animal_crop();
    const std::string base_dir = "/tmp/scabin_tests/animal_snap_" + std::to_string(::getpid());

    AnimalSnapshotWriterConfig cfg;
    cfg.output_dir = base_dir;
    cfg.max_queue  = 4;
    AnimalSnapshotWriter writer(cfg);
    writer.start();

    cv::Mat                img(120, 160, CV_8UC3, cv::Scalar(40, 80, 120));
    std::vector<AnimalDet> dets;
    dets.push_back(AnimalDet{20.0f, 30.0f, 100.0f, 110.0f, 0.88f, YoloDecoder::kCocoDog});
    writer.enqueue(img, dets, 2, "dog", 0.88f);
    writer.close();

    CHECK(writer.saved_count() == 1 && writer.dropped_count() == 0,
          "close flushes enqueued animal snapshot");

    std::vector<std::string> jpgs;
    find_jpgs(base_dir, jpgs);
    CHECK(jpgs.size() == 1, "one JPEG snapshot file created on disk");
    if (!jpgs.empty()) {
        struct stat st {};
        CHECK(::stat(jpgs[0].c_str(), &st) == 0 && (st.st_mode & 0777) == 0600 && st.st_size > 0,
              "saved animal JPEG has mode 0600 and non-zero size");
    }

    const std::string rm_cmd = "rm -rf '" + base_dir + "'";
    std::system(rm_cmd.c_str());

    std::printf("\n[test_animal_snapshot_writer] %d checks, %d failed\n", checks, failed);
    return failed ? 1 : 0;
}
