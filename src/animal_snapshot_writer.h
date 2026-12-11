#pragma once

#include "sos1_config.h"
#include "yolo_post.h"

#include <opencv2/core.hpp>

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

struct AnimalSnapshotWriterConfig {
    std::string output_dir = "recordings/animals";
    std::size_t max_queue  = 32;
    // PRIVACY (anh Sy 07/12: no image of people is stored). One small crop PER animal box, never
    // the whole frame and never the area between two animals. Defaults mirror
    // config/sos1_pet_alone.json (pet_alone.snapshot_*).
    double crop_margin        = 0.15; // each box grown by this fraction of its size per side
    double max_crop_area_frac = 0.25; // a crop larger than this share of the frame is NOT saved
    int    max_crops          = 4;    // crops per event (highest scores first); never above
                                      // kSnapshotMaxCropsCeiling (4), whatever is configured
    // Wall clock in ms used for file names; empty = system clock. Tests inject a fixed value.
    std::function<std::int64_t()> wall_clock_ms;
};

// Policy (anh Sy 07/12): a snapshot is only taken when NO person is in the frame. `person_dets` =
// person boxes decoded in this YOLO run (down to person_low_thr with the Byte tracker),
// `live_tracks` = tracker tracks that are active or only just lost. Both the instantaneous animal
// alert and the pet-alone Start go through this.
inline bool animal_snapshot_allowed(std::size_t person_dets, std::size_t live_tracks) {
    return person_dets == 0 && live_tracks == 0;
}

// What a snapshot may contain: one crop per animal box. Each box is grown by `margin` and clamped
// to the frame. A box is dropped (nothing is saved for it) when it is degenerate, when the box
// itself or its clamped crop covers more than `max_area_frac` of the frame (a box spilling over
// the frame edges or filling it would otherwise save the whole scene), or when more than
// `max_crops` boxes qualify (the lowest scores go first). Crops are never merged: the area
// between two animals is never part of any crop. Empty result = no snapshot at all.
struct AnimalCrop {
    cv::Rect   rect;
    AnimalDet  det; // in frame coordinates
};
std::vector<AnimalCrop> animal_snapshot_crops(int frame_w, int frame_h,
                                              const std::vector<AnimalDet>& detections, double margin,
                                              double max_area_frac, int max_crops);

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

    // Cuts animal_snapshot_crops() out of the frame before queueing, so nothing else in the frame
    // reaches the queue or the disk. The CALLER must also refuse the call when people are in the
    // frame (people next to the pet could be inside a crop) and should pass only the animals it
    // wants shown (pet-alone passes the ones inside the cabin).
    void enqueue(const cv::Mat& frame_bgr, std::vector<AnimalDet> detections, int cabin_id,
                 const std::string& species, float best_score);

    bool enabled() const {
        return !config_.output_dir.empty();
    }
    // Files written. Every file has a unique name and an existing file is never overwritten, so
    // this equals the number of new files on disk.
    std::uint64_t saved_count() const {
        return saved_count_.load();
    }
    std::uint64_t dropped_count() const {
        return dropped_count_.load();
    }
    std::uint64_t rejected_count() const { // events with no crop inside the limits
        return rejected_count_.load();
    }

private:
    struct SnapshotJob {
        std::vector<cv::Mat>   frames;     // one per crop
        std::vector<AnimalDet> detections; // crop coordinates, parallel to `frames`
        int                    cabin_id = 1;
        std::string            species;
        float                  best_score = 0.0f;
        std::int64_t           wall_ms    = 0;
        std::uint64_t          seq        = 0; // per-writer event number, part of every file name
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
    std::atomic<std::uint64_t> rejected_count_{0};
    std::atomic<std::uint64_t> next_seq_{1};
};
