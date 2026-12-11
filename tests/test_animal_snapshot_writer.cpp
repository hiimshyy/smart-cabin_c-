#include "animal_snapshot_writer.h"

#include <opencv2/core.hpp>
#include <opencv2/imgcodecs.hpp>

#include <atomic>
#include <cstdio>
#include <thread>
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

// QA re-review P0 + round 3 (anh Sy 07/12: no image of people is stored): the files are small
// crops, one per animal box. Never the whole frame, never the area between two animals.
void test_snapshot_is_only_the_animal_crop() {
    std::printf("test_snapshot_is_only_the_animal_crop\n");
    const AnimalDet dog{40.0f, 60.0f, 120.0f, 160.0f, 0.9f, YoloDecoder::kCocoDog};
    const AnimalDet cat{200.0f, 20.0f, 240.0f, 50.0f, 0.8f, YoloDecoder::kCocoCat};

    CHECK(animal_snapshot_allowed(0, 0), "no person, no track: a snapshot may be taken");
    CHECK(!animal_snapshot_allowed(1, 0), "a person detected in this run: no snapshot");
    CHECK(!animal_snapshot_allowed(0, 1), "a live or just-lost track: no snapshot");
    CHECK(!animal_snapshot_allowed(2, 3), "people with the pet: no snapshot");

    // The geometry (pure function), frame 320x240 = 76800 px, limit 25% = 19200 px.
    auto crops = animal_snapshot_crops(320, 240, {dog}, 0.15, 0.25, 4);
    CHECK(crops.size() == 1 && crops[0].rect == cv::Rect(28, 45, 104, 130),
          "one crop = the box grown by 15% of its size on every side");
    crops = animal_snapshot_crops(320, 240, {dog}, 0.0, 0.25, 4);
    CHECK(crops.size() == 1 && crops[0].rect == cv::Rect(40, 60, 80, 100), "margin 0 = the tight box");

    // Two animals: two crops, never their union.
    crops = animal_snapshot_crops(320, 240, {dog, cat}, 0.0, 0.25, 4);
    CHECK(crops.size() == 2 && crops[0].rect == cv::Rect(40, 60, 80, 100) &&
              crops[1].rect == cv::Rect(200, 20, 40, 30),
          "QA round 3: two animals give two separate crops (highest score first)");
    {
        int covered = 0;
        for (const AnimalCrop& c : crops) covered += c.rect.width * c.rect.height;
        CHECK(covered == 80 * 100 + 40 * 30 && covered < 200 * 140,
              "QA round 3: the pixels kept are far fewer than the union of the two boxes");
    }
    // The gap between two far-apart animals is in no crop.
    for (const AnimalCrop& c : crops) {
        CHECK(!(c.rect.x <= 160 && c.rect.x + c.rect.width >= 160),
              "QA round 3: no crop reaches the middle of the frame between the animals");
    }

    // A box spilling over the frame edges, or filling the frame, is not saved at all.
    CHECK(animal_snapshot_crops(100, 100, {AnimalDet{-30.0f, -30.0f, 400.0f, 400.0f, 0.9f, 16}}, 0.5,
                                0.25, 4).empty(),
          "QA round 3: a box covering the whole frame gives NO crop (was: the full frame)");
    CHECK(animal_snapshot_crops(320, 240, {AnimalDet{-500.0f, 10.0f, 900.0f, 60.0f, 0.9f, 16}}, 0.15, 0.25, 4)
              .empty(),
          "QA round 3: a very wide box that spills over both sides is not saved");
    CHECK(animal_snapshot_crops(320, 240, {AnimalDet{10.0f, 10.0f, 270.0f, 200.0f, 0.9f, 16}}, 0.0, 0.25, 4)
              .empty(),
          "QA round 3: a box above the area limit is not saved");
    // The limit applies to the grown crop too: a box just under the limit plus the margin is over it.
    CHECK(animal_snapshot_crops(320, 240, {AnimalDet{20.0f, 20.0f, 160.0f, 150.0f, 0.9f, 16}}, 0.15, 0.25, 4)
              .empty() &&
              animal_snapshot_crops(320, 240, {AnimalDet{20.0f, 20.0f, 160.0f, 150.0f, 0.9f, 16}}, 0.0, 0.25,
                                    4).size() == 1,
          "the area limit is checked on the crop after the margin");
    // A box that sticks out a little is clamped, still under the limit.
    crops = animal_snapshot_crops(320, 240, {AnimalDet{-10.0f, 20.0f, 50.0f, 80.0f, 0.9f, 16}}, 0.0, 0.25, 4);
    CHECK(crops.size() == 1 && crops[0].rect == cv::Rect(0, 20, 50, 60), "a small overhang is clamped");
    // A rejected animal does not stop a good one.
    crops = animal_snapshot_crops(100, 100, {AnimalDet{-30.0f, -30.0f, 400.0f, 400.0f, 0.99f, 16},
                                             AnimalDet{10.0f, 10.0f, 30.0f, 30.0f, 0.5f, 15}},
                                  0.0, 0.25, 4);
    CHECK(crops.size() == 1 && crops[0].rect == cv::Rect(10, 10, 20, 20), "only the oversized box is dropped");
    // max_crops keeps the highest scores.
    {
        std::vector<AnimalDet> many;
        for (int i = 0; i < 6; ++i) {
            many.push_back(AnimalDet{10.0f + 20 * i, 10.0f, 25.0f + 20 * i, 25.0f, 0.5f + 0.05f * i, 16});
        }
        crops = animal_snapshot_crops(320, 240, many, 0.0, 0.25, 3);
        CHECK(crops.size() == 3 && crops[0].det.score > crops[2].det.score && crops[2].det.score >= 0.64f,
              "max_crops keeps the best-scoring boxes");
    }
    CHECK(animal_snapshot_crops(320, 240, {}, 0.15, 0.25, 4).empty(), "no animal, no crop");
    CHECK(animal_snapshot_crops(320, 240, {AnimalDet{50.0f, 50.0f, 50.0f, 90.0f, 0.9f, 16}}, 0.15, 0.25, 4)
              .empty(),
          "a degenerate box is not a crop");
    CHECK(animal_snapshot_crops(0, 0, {dog}, 0.15, 0.25, 4).empty(), "an empty frame has no crop");
    CHECK(animal_snapshot_crops(320, 240, {dog}, 0.15, 0.0, 4).empty() &&
              animal_snapshot_crops(320, 240, {dog}, 0.15, 0.25, 0).empty(),
          "a zero area limit or zero crops saves nothing");

    // Then the files. A "person" (green) sits BETWEEN the two animals and one more at the side.
    const std::string base_dir = "/tmp/scabin_tests/animal_crop_" + std::to_string(::getpid());
    AnimalSnapshotWriterConfig cfg;
    cfg.output_dir = base_dir;
    AnimalSnapshotWriter writer(cfg);
    writer.start();
    cv::Mat frame(240, 320, CV_8UC3, cv::Scalar(40, 80, 120));
    frame(cv::Rect(140, 20, 40, 200)).setTo(cv::Scalar(0, 255, 0)); // the person, between the animals
    frame(cv::Rect(280, 100, 30, 100)).setTo(cv::Scalar(0, 255, 0)); // and another at the side
    CHECK(has_marker_pixel(frame), "setup: the full frame contains the markers");
    writer.enqueue(frame, {dog, cat}, 2, "cat_dog", 0.9f);
    writer.enqueue(frame, {}, 2, "dog", 0.9f);                                          // no box
    writer.enqueue(frame, {AnimalDet{-30.0f, -30.0f, 400.0f, 400.0f, 0.9f, 16}}, 2, "dog", 0.9f); // full frame
    writer.close();
    CHECK(writer.saved_count() == 2, "QA round 3: two crops saved; the empty and the full-frame events are not");
    CHECK(writer.rejected_count() == 2, "the two refused events are counted");
    std::vector<std::string> jpgs;
    find_jpgs(base_dir, jpgs);
    CHECK(jpgs.size() == 2, "two files on disk, none of full-frame size");
    for (const std::string& path : jpgs) {
        const cv::Mat saved = cv::imread(path);
        CHECK(!saved.empty() && saved.cols * saved.rows <= 0.25 * 320 * 240,
              "QA round 3: every file is at most 25% of the frame");
        CHECK(!saved.empty() && !(saved.cols == 320 && saved.rows == 240), "no file is the full frame");
        CHECK(!saved.empty() && !has_marker_pixel(saved), "QA: no person pixel in any saved file");
    }
    const std::string rm_cmd = "rm -rf '" + base_dir + "'";
    std::system(rm_cmd.c_str());
}

// QA round 4: two events in the same millisecond must not overwrite each other, and
// saved_count must be the number of files that really exist.
void test_file_names_are_unique() {
    std::printf("test_file_names_are_unique\n");
    const std::string base_dir = "/tmp/scabin_tests/animal_names_" + std::to_string(::getpid());
    std::system(("rm -rf '" + base_dir + "'").c_str());
    const auto fixed_clock = [] { return std::int64_t{1796644800123LL}; }; // one millisecond, always
    const AnimalDet dog{40.0f, 60.0f, 80.0f, 100.0f, 0.9f, YoloDecoder::kCocoDog};
    const cv::Scalar color_a(40, 80, 120), color_b(200, 10, 10);

    AnimalSnapshotWriterConfig cfg;
    cfg.output_dir    = base_dir;
    cfg.wall_clock_ms = fixed_clock;
    {
        AnimalSnapshotWriter writer(cfg);
        writer.start();
        cv::Mat frame(240, 320, CV_8UC3, color_a);
        // The instantaneous alert and the pet-alone Start, plus one more: same cabin, same species,
        // same millisecond.
        writer.enqueue(frame, {dog}, 2, "dog", 0.9f);
        writer.enqueue(frame, {dog}, 2, "dog", 0.9f);
        writer.enqueue(frame, {dog}, 2, "dog", 0.9f);
        writer.close();
        std::vector<std::string> files;
        find_jpgs(base_dir, files);
        CHECK(writer.saved_count() == 3 && files.size() == 3,
              "QA round 4: three events in one millisecond give three files, saved_count == files");
    }
    {
        // A second writer instance (or a restart) in the same millisecond: its first event gets the
        // same event number, so the name collides with the old file. Nothing may be overwritten.
        AnimalSnapshotWriter writer(cfg);
        writer.start();
        cv::Mat frame(240, 320, CV_8UC3, color_b);
        writer.enqueue(frame, {dog}, 2, "dog", 0.9f);
        writer.close();
        std::vector<std::string> files;
        find_jpgs(base_dir, files);
        CHECK(writer.saved_count() == 1 && files.size() == 4,
              "QA round 4: a colliding name gets a new name; four files exist, none replaced");
        int a = 0, b = 0;
        for (const std::string& path : files) {
            const cv::Mat img = cv::imread(path);
            if (img.empty()) continue;
            const cv::Vec3b px = img.at<cv::Vec3b>(0, 0);
            if (px[0] == 40 && px[1] == 80 && px[2] == 120) ++a;
            if (px[0] == 200 && px[1] == 10 && px[2] == 10) ++b;
        }
        CHECK(a == 3 && b == 1, "the three first-writer files still hold their own image, plus the new one");
    }
    std::system(("rm -rf '" + base_dir + "'").c_str());
}

// QA round 5: the name is reserved atomically (O_CREAT|O_EXCL). Two writers that use the same
// names at the same time must neither overwrite nor truncate each other, and saved_count must
// be the number of whole files that exist.
void test_concurrent_writers_never_overwrite() {
    std::printf("test_concurrent_writers_never_overwrite\n");
    const std::string base_dir = "/tmp/scabin_tests/animal_race_" + std::to_string(::getpid());
    std::system(("rm -rf '" + base_dir + "'").c_str());
    const auto fixed_clock = [] { return std::int64_t{1796644800123LL}; };
    const AnimalDet dog{40.0f, 60.0f, 80.0f, 100.0f, 0.9f, YoloDecoder::kCocoDog};
    AnimalSnapshotWriterConfig cfg;
    cfg.output_dir    = base_dir;
    cfg.wall_clock_ms = fixed_clock;
    cfg.max_queue     = 256;
    constexpr int kEvents = 40;
    AnimalSnapshotWriter writer_a(cfg), writer_b(cfg); // both start counting events at 1: same names
    writer_a.start();
    writer_b.start();
    const cv::Mat frame_a(240, 320, CV_8UC3, cv::Scalar(40, 80, 120));
    const cv::Mat frame_b(240, 320, CV_8UC3, cv::Scalar(200, 10, 10));
    std::atomic<bool> go{false};
    std::thread       ta([&] {
        while (!go.load()) {}
        for (int i = 0; i < kEvents; ++i) writer_a.enqueue(frame_a, {dog}, 2, "dog", 0.9f);
    });
    std::thread tb([&] {
        while (!go.load()) {}
        for (int i = 0; i < kEvents; ++i) writer_b.enqueue(frame_b, {dog}, 2, "dog", 0.9f);
    });
    go.store(true);
    ta.join();
    tb.join();
    writer_a.close();
    writer_b.close();
    std::vector<std::string> files;
    find_jpgs(base_dir, files);
    CHECK(writer_a.dropped_count() == 0 && writer_b.dropped_count() == 0, "setup: nothing dropped from the queues");
    CHECK(writer_a.saved_count() + writer_b.saved_count() == 2 * kEvents &&
              files.size() == static_cast<std::size_t>(2 * kEvents),
          "QA round 5: 80 events from two racing writers give 80 files, saved_count == files");
    int a = 0, b = 0, broken = 0;
    for (const std::string& path : files) {
        const cv::Mat img = cv::imread(path);
        if (img.empty()) { ++broken; continue; }
        const cv::Vec3b px = img.at<cv::Vec3b>(0, 0);
        if (px[0] == 40 && px[1] == 80 && px[2] == 120) ++a;
        if (px[0] == 200 && px[1] == 10 && px[2] == 10) ++b;
    }
    CHECK(broken == 0 && a == kEvents && b == kEvents,
          "every file is whole and holds its own writer's image: none overwritten, none truncated");
    std::system(("rm -rf '" + base_dir + "'").c_str());
}

// QA round 4: the number of crops per event has a hard ceiling of 4, whatever is configured.
void test_crop_ceiling() {
    std::printf("test_crop_ceiling\n");
    CHECK(kSnapshotMaxCropsCeiling == 4, "the ceiling is 4");
    const std::string base_dir = "/tmp/scabin_tests/animal_ceiling_" + std::to_string(::getpid());
    std::system(("rm -rf '" + base_dir + "'").c_str());
    AnimalSnapshotWriterConfig cfg;
    cfg.output_dir = base_dir;
    cfg.max_crops  = 10; // asks for more than the ceiling
    AnimalSnapshotWriter writer(cfg);
    writer.start();
    cv::Mat                frame(240, 320, CV_8UC3, cv::Scalar(40, 80, 120));
    std::vector<AnimalDet> many;
    for (int i = 0; i < 8; ++i) {
        many.push_back(AnimalDet{10.0f + 38.0f * i, 10.0f, 30.0f + 38.0f * i, 40.0f, 0.5f + 0.04f * i,
                                 YoloDecoder::kCocoDog});
    }
    writer.enqueue(frame, many, 2, "dog", 0.9f);
    writer.close();
    std::vector<std::string> files;
    find_jpgs(base_dir, files);
    CHECK(files.size() == 4 && writer.saved_count() == 4,
          "QA round 4: eight boxes with max_crops=10 still give at most 4 files");
    std::system(("rm -rf '" + base_dir + "'").c_str());
}

} // namespace

int main() {
    test_file_names_are_unique();
    test_concurrent_writers_never_overwrite();
    test_crop_ceiling();
    test_snapshot_is_only_the_animal_crop();
    const std::string base_dir = "/tmp/scabin_tests/animal_snap_" + std::to_string(::getpid());

    AnimalSnapshotWriterConfig cfg;
    cfg.output_dir = base_dir;
    cfg.max_queue  = 4;
    AnimalSnapshotWriter writer(cfg);
    writer.start();

    cv::Mat                img(120, 160, CV_8UC3, cv::Scalar(40, 80, 120));
    std::vector<AnimalDet> dets;
    dets.push_back(AnimalDet{20.0f, 30.0f, 60.0f, 70.0f, 0.88f, YoloDecoder::kCocoDog});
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
