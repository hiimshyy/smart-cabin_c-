#include "animal_snapshot_writer.h"

#include "log/logger.h"

#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <cmath>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <string>
#include <unistd.h>
#include <sys/stat.h>
#include <utility>

namespace {

bool ensure_dir_recursive(const std::string& dir) {
    if (dir.empty()) return false;
    std::string cur;
    for (std::size_t i = 0; i < dir.size(); ++i) {
        cur.push_back(dir[i]);
        if (dir[i] == '/' || i + 1 == dir.size()) {
            if (cur == "/") continue;
            if (::mkdir(cur.c_str(), 0755) != 0 && errno != EEXIST) {
                return false;
            }
        }
    }
    return true;
}

std::int64_t now_wall_ms() {
    using clock = std::chrono::system_clock;
    return std::chrono::duration_cast<std::chrono::milliseconds>(clock::now().time_since_epoch())
        .count();
}

void format_local_date_and_stamp(std::int64_t wall_ms, std::string& out_date,
                                 std::string& out_stamp) {
    const std::time_t secs = static_cast<std::time_t>(wall_ms / 1000);
    const int         ms   = static_cast<int>(wall_ms % 1000);
    std::tm           tm_buf{};
    localtime_r(&secs, &tm_buf);

    char date_buf[32];
    std::snprintf(date_buf, sizeof(date_buf), "%04d-%02d-%02d", tm_buf.tm_year + 1900,
                  tm_buf.tm_mon + 1, tm_buf.tm_mday);
    out_date = date_buf;

    char stamp_buf[48];
    std::snprintf(stamp_buf, sizeof(stamp_buf), "%04d%02d%02d_%02d%02d%02d_%03d",
                  tm_buf.tm_year + 1900, tm_buf.tm_mon + 1, tm_buf.tm_mday, tm_buf.tm_hour,
                  tm_buf.tm_min, tm_buf.tm_sec, ms < 0 ? 0 : ms);
    out_stamp = stamp_buf;
}

// Creates `<base>.jpg` (or `<base>_dupN.jpg`) as a NEW file and writes `bytes` to it. The name is
// reserved by open(O_CREAT|O_EXCL), so it is atomic: an existing file is never opened for writing.
// On any failure after the name was reserved the partial file is removed.
bool write_new_file(const std::string& base, const std::vector<unsigned char>& bytes,
                    std::string& written_path) {
    for (int dup = 0; dup < 1000; ++dup) {
        const std::string path =
            dup == 0 ? base + ".jpg" : base + "_dup" + std::to_string(dup) + ".jpg";
        const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (fd < 0) {
            if (errno == EEXIST) continue; // somebody has this name: try the next one
            return false;
        }
        std::size_t done = 0;
        bool        ok   = true;
        while (done < bytes.size()) {
            const ssize_t n = ::write(fd, bytes.data() + done, bytes.size() - done);
            if (n < 0) {
                if (errno == EINTR) continue;
                ok = false;
                break;
            }
            done += static_cast<std::size_t>(n);
        }
        if (::close(fd) != 0) ok = false;
        if (!ok) {
            ::unlink(path.c_str());
            return false;
        }
        written_path = path;
        return true;
    }
    return false; // a thousand names taken: give up rather than overwrite
}

} // namespace

std::vector<AnimalCrop> animal_snapshot_crops(int frame_w, int frame_h,
                                              const std::vector<AnimalDet>& detections, double margin,
                                              double max_area_frac, int max_crops) {
    std::vector<AnimalCrop> out;
    if (frame_w <= 0 || frame_h <= 0 || max_crops <= 0 || !(max_area_frac > 0.0)) return out;
    const double frame_area = static_cast<double>(frame_w) * frame_h;
    const double limit      = max_area_frac * frame_area;
    const double m          = std::max(0.0, margin);

    std::vector<const AnimalDet*> order;
    for (const AnimalDet& d : detections) order.push_back(&d);
    std::stable_sort(order.begin(), order.end(),
                     [](const AnimalDet* a, const AnimalDet* b) { return a->score > b->score; });

    for (const AnimalDet* d : order) {
        if (static_cast<int>(out.size()) >= max_crops) break;
        if (!std::isfinite(d->x1) || !std::isfinite(d->y1) || !std::isfinite(d->x2) ||
            !std::isfinite(d->y2) || !(d->x2 > d->x1) || !(d->y2 > d->y1)) {
            continue;
        }
        const double bw = static_cast<double>(d->x2) - d->x1;
        const double bh = static_cast<double>(d->y2) - d->y1;
        if (bw * bh > limit) continue; // the box itself is too big (also: spills over the frame)
        const double mx  = bw * m;
        const double my  = bh * m;
        const int    rx1 = std::max(0, static_cast<int>(std::floor(d->x1 - mx)));
        const int    ry1 = std::max(0, static_cast<int>(std::floor(d->y1 - my)));
        const int    rx2 = std::min(frame_w, static_cast<int>(std::ceil(d->x2 + mx)));
        const int    ry2 = std::min(frame_h, static_cast<int>(std::ceil(d->y2 + my)));
        if (rx2 <= rx1 || ry2 <= ry1) continue;
        if (static_cast<double>(rx2 - rx1) * (ry2 - ry1) > limit) continue;
        AnimalCrop crop;
        crop.rect = cv::Rect(rx1, ry1, rx2 - rx1, ry2 - ry1);
        crop.det  = *d;
        out.push_back(crop);
    }
    return out;
}

AnimalSnapshotWriter::AnimalSnapshotWriter(AnimalSnapshotWriterConfig config)
    : config_(std::move(config)) {}

AnimalSnapshotWriter::~AnimalSnapshotWriter() {
    close();
}

void AnimalSnapshotWriter::start() {
    if (!enabled() || running_.load()) return;
    stop_requested_ = false;
    running_.store(true);
    worker_ = std::thread(&AnimalSnapshotWriter::worker_loop, this);
}

void AnimalSnapshotWriter::close() {
    if (!running_.load() && !worker_.joinable()) return;
    {
        std::lock_guard<std::mutex> lock(mtx_);
        stop_requested_ = true;
    }
    cv_.notify_all();
    if (worker_.joinable()) {
        worker_.join();
    }
    running_.store(false);
}

void AnimalSnapshotWriter::enqueue(const cv::Mat& frame_bgr, std::vector<AnimalDet> detections,
                                   int cabin_id, const std::string& species, float best_score) {
    if (!enabled() || !running_.load() || frame_bgr.empty()) return;

    const std::vector<AnimalCrop> crops =
        animal_snapshot_crops(frame_bgr.cols, frame_bgr.rows, detections, config_.crop_margin,
                              config_.max_crop_area_frac,
                              std::min(config_.max_crops, kSnapshotMaxCropsCeiling));
    if (crops.empty()) {
        rejected_count_.fetch_add(1);
        LOG_WARN("animal", "snapshot not saved: no animal box within the crop limits");
        return;
    }
    SnapshotJob job;
    for (const AnimalCrop& crop : crops) {
        job.frames.push_back(frame_bgr(crop.rect).clone()); // only these regions are ever kept
        AnimalDet d = crop.det;                              // drawn in crop coordinates
        d.x1 -= static_cast<float>(crop.rect.x);
        d.x2 -= static_cast<float>(crop.rect.x);
        d.y1 -= static_cast<float>(crop.rect.y);
        d.y2 -= static_cast<float>(crop.rect.y);
        job.detections.push_back(d);
    }
    job.cabin_id   = cabin_id;
    job.species    = species;
    job.best_score = best_score;
    job.wall_ms    = config_.wall_clock_ms ? config_.wall_clock_ms() : now_wall_ms();
    job.seq        = next_seq_.fetch_add(1);

    {
        std::lock_guard<std::mutex> lock(mtx_);
        const std::size_t           cap = std::max<std::size_t>(1, config_.max_queue);
        if (queue_.size() >= cap) {
            queue_.pop_front();
            dropped_count_.fetch_add(1);
        }
        queue_.push_back(std::move(job));
    }
    cv_.notify_one();
}

void AnimalSnapshotWriter::worker_loop() {
    while (true) {
        SnapshotJob job;
        {
            std::unique_lock<std::mutex> lock(mtx_);
            cv_.wait(lock, [&] { return stop_requested_ || !queue_.empty(); });
            if (queue_.empty() && stop_requested_) break;
            job = std::move(queue_.front());
            queue_.pop_front();
        }

        std::string date_dir;
        std::string stamp;
        format_local_date_and_stamp(job.wall_ms, date_dir, stamp);
        const std::string sub_dir = config_.output_dir + "/" + date_dir;
        if (!ensure_dir_recursive(sub_dir)) {
            LOG_WARN("animal", "failed to prepare snapshot directory");
            continue;
        }

        for (std::size_t i = 0; i < job.frames.size(); ++i) {
            cv::Mat&         img = job.frames[i];
            const AnimalDet& d   = job.detections[i];
            const int x1 = std::max(0, static_cast<int>(d.x1));
            const int y1 = std::max(0, static_cast<int>(d.y1));
            const int x2 = std::min(img.cols - 1, static_cast<int>(d.x2));
            const int y2 = std::min(img.rows - 1, static_cast<int>(d.y2));
            if (x2 > x1 && y2 > y1) {
                cv::rectangle(img, cv::Point(x1, y1), cv::Point(x2, y2), cv::Scalar(0, 165, 255), 2);
                char label[64];
                std::snprintf(label, sizeof(label), "%s %.2f", coco_animal_name(d.class_id),
                              d.score);
                cv::putText(img, label, cv::Point(x1, std::max(18, y1 - 6)),
                            cv::FONT_HERSHEY_SIMPLEX, 0.6, cv::Scalar(0, 165, 255), 2);
            }

            // cabin + species + time + event number + crop number: two events in the same
            // millisecond (instantaneous alert and pet-alone Start) never share a name.
            char filename[192];
            std::snprintf(filename, sizeof(filename), "/cabin%d_%s_%s_e%llu_c%zu",
                          job.cabin_id, job.species.empty() ? "animal" : job.species.c_str(),
                          stamp.c_str(), static_cast<unsigned long long>(job.seq), i + 1);
            // The image is encoded first, then written into a file whose NAME IS RESERVED
            // ATOMICALLY by open(O_CREAT|O_EXCL): of two writers (or a restart) racing for the
            // same name exactly one gets it and the other takes the next _dupN. Nothing is ever
            // overwritten, and saved_count only grows once the whole file is on disk.
            const std::vector<int> params = {cv::IMWRITE_JPEG_QUALITY, 90};
            std::vector<unsigned char> encoded;
            if (!cv::imencode(".jpg", img, encoded, params) || encoded.empty()) {
                LOG_WARN("animal", "failed to encode snapshot species=%s", job.species.c_str());
                continue;
            }
            std::string written_path;
            if (write_new_file(sub_dir + filename, encoded, written_path)) {
                saved_count_.fetch_add(1);
                LOG_INFO("animal", "snapshot saved species=%s score=%.2f", job.species.c_str(),
                         job.best_score);
            } else {
                LOG_WARN("animal", "failed to write snapshot species=%s", job.species.c_str());
            }
        }
    }
}
