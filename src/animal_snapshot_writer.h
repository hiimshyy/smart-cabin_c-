#pragma once

#include "yolo_post.h"

#include <opencv2/core.hpp>

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

struct AnimalSnapshotWriterConfig {
    std::string output_dir = "recordings/animals";
    std::size_t max_queue  = 32;
    // PRIVACY (anh Sy 07/12: no image of people is stored). The file is never the whole frame:
    // only the animal boxes plus this fraction of their size on each side. 0 = the tight boxes.
    // Default mirrors config/sos1_pet_alone.json (pet_alone.snapshot_crop_margin).
    double crop_margin = 0.15;
};

// Policy (anh Sy 07/12): a snapshot is only taken when NO person is in the frame. `person_dets` =
// person boxes decoded in this YOLO run (down to person_low_thr with the Byte tracker),
// `live_tracks` = tracker tracks that are active or only just lost. Both the instantaneous animal
// alert and the pet-alone Start go through this.
inline bool animal_snapshot_allowed(std::size_t person_dets, std::size_t live_tracks) {
    return person_dets == 0 && live_tracks == 0;
}

// The part of the frame a snapshot may contain: the union of the animal boxes grown by `margin`
// on each side and clamped to the frame. Empty when there is no usable box, in which case
// nothing is saved at all.
cv::Rect animal_snapshot_crop_rect(int frame_w, int frame_h, const std::vector<AnimalDet>& detections,
                                   double margin);

// Non-blocking background writer for animal detection snapshots.
// Bounded drop-oldest queue keeps the main inference loop off disk I/O.
class AnimalSnapshotWriter {
public:
    explicit AnimalSnapshotWriter(AnimalSnapshotWriterConfig config = {});
    ~AnimalSnapshotWriter();

    AnimalSnapshotWriter(const AnimalSnapshotWriter&)            = delete;
    AnimalSnapshotWriter& operator=(const AnimalSnapshotWriter&) = delete;

    void start();
    void close();

    // Crops to animal_snapshot_crop_rect() before queueing, so a person elsewhere in the frame
    // never reaches the queue or the disk. The CALLER must also refuse the call when people are
    // in the frame (people next to the pet could be inside the crop).
    void enqueue(const cv::Mat& frame_bgr, std::vector<AnimalDet> detections, int cabin_id,
                 const std::string& species, float best_score);

    bool enabled() const {
        return !config_.output_dir.empty();
    }
    std::uint64_t saved_count() const {
        return saved_count_.load();
    }
    std::uint64_t dropped_count() const {
        return dropped_count_.load();
    }

private:
    struct SnapshotJob {
        cv::Mat                frame;
        std::vector<AnimalDet> detections;
        int                    cabin_id = 1;
        std::string            species;
        float                  best_score = 0.0f;
        std::int64_t           wall_ms    = 0;
    };

    void worker_loop();

    AnimalSnapshotWriterConfig config_;
    std::mutex                 mtx_;
    std::condition_variable    cv_;
    std::deque<SnapshotJob>    queue_;
    bool                       stop_requested_ = false;
    std::thread                worker_;
    std::atomic<bool>          running_{false};
    std::atomic<std::uint64_t> saved_count_{0};
    std::atomic<std::uint64_t> dropped_count_{0};
};
