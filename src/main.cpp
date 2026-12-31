// Face recognition realtime demo on Orange Pi A733 NPU.
//
// Two modes:
//  1. SCRFD-only (no --person-model):
//     capture -> SCRFD detect -> align -> recog -> match DB -> draw
//     Simple, stateless, ~25 FPS on USB cam.
//
//  2. YOLO + SCRFD + Tracker (--person-model provided):
//     capture -> YOLO person -> Tracker (IoU) -> SCRFD face
//              -> face-to-track associate -> recog scheduled -> draw
//     Robust identity persistence for elevator-style scenes where people
//     turn their back to the camera. ~15 FPS with all 3 NPU models.
//
// This file is model initialization + pipeline orchestration + shutdown.
// CLI parsing (app_config), threaded video capture/display (video_io),
// overlay/HUD drawing (overlay), and the benchmark summary (benchmark) live in
// their own modules (spec main-cpp-refactor).

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <opencv2/core.hpp>
#include <opencv2/highgui.hpp>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>
#include <opencv2/videoio.hpp>

#include <awnn_lib.h>

#include "detect_pre.h"
#include "detection.h"
#include "face_align.h"
#include "face_db.h"
#include "face_quality.h"
#include "face_recog.h"
#include "face_track_assoc.h"
#include "interaction.h"
#include "log/logger.h"
#include "match_engine.h"
#include "person_tracker.h"
#include "resident_catalog.h"
#include "resident_db.h"
#include "resident_reconcile.h"
#include "resident_self_enroll.h"
#include "scrfd_post.h"
#include "track_recog_accumulator.h"
#include "yolo_post.h"

#include "animal_snapshot_writer.h"
#include "app_config.h"
#include "benchmark.h"
#include "cabin_config.h"
#include "call_tracker.h"
#include "door_inference.h"
#include "edge_client.h"
#include "elevator_registers.h"
#include "elevator_state.h"
#include "event_video_recorder.h"
#include "face_label.h"
#include "cabin_signal.h"
#include "fall_config.h"
#include "fall_detector.h"
#include "floor_call_coordinator.h"
#include "occupancy_config.h"
#include "occupancy_counter.h"
#include "occupancy_guard.h"
#include "occupancy_state.h"
#include "pet_alone_rule.h"
#include "sos1_config.h"
#include "sos_event.h"
#include "overlay.h"
#include "socketio_client.h"
#include "system_metrics.h"
#include "traffic_log_writer.h"
#include "trip_assembler.h"
#include "video_io.h"
#include <memory>

static constexpr int NPU_INPUT_W = 640;
static constexpr int NPU_INPUT_H = 640;
static constexpr int CAM_W       = 640;
static constexpr int CAM_H       = 480;

static double now_ms() {
    using namespace std::chrono;
    return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}

static std::int64_t wall_now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

static std::string make_session_hex() {
    std::random_device  rd;
    const std::uint64_t val =
        (static_cast<std::uint64_t>(rd()) << 32) ^ static_cast<std::uint64_t>(rd()) ^
        static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    char buf[20];
    std::snprintf(buf, sizeof(buf), "%016llx", (unsigned long long)(val ? val : 1ULL));
    return std::string(buf);
}

struct TimestampedFloorDecision {
    FloorCallDecision decision;
    double            timestamp_ms = 0.0;
};

struct FloorDecisionInbox {
    void push(TimestampedFloorDecision item) {
        std::lock_guard<std::mutex> lock(mtx);
        if (queue.size() >= 256) queue.pop_front();
        queue.push_back(std::move(item));
    }
    void drain(std::vector<TimestampedFloorDecision>& out) {
        out.clear();
        std::lock_guard<std::mutex> lock(mtx);
        while (!queue.empty()) {
            out.push_back(std::move(queue.front()));
            queue.pop_front();
        }
    }
    std::mutex                           mtx;
    std::deque<TimestampedFloorDecision> queue;
};

static std::atomic<bool> g_stop{false};
static void              on_signal(int) {
                 g_stop.store(true);
}

static DoorTrackSummary summarize_door_tracks(const std::vector<TrackView>& tracks,
                                              const std::set<int>&          confirmed_track_ids,
                                              bool                          operational) {
    DoorTrackSummary summary;
    for (const auto& track : tracks) {
        if (track.state != ByteTrackState::Tracked && track.state != ByteTrackState::Lost) continue;
        ++summary.active;
        if (!track.identity.latched || track.identity.resident_id < 0 ||
            (operational && !confirmed_track_ids.count(track.id)))
            ++summary.unresolved;
        if (track.state == ByteTrackState::Tracked && !track.predicted_only) ++summary.tracked;
    }
    return summary;
}

int main(int argc, char** argv) {
    // ---- Parse CLI --------------------------------------------------------
    AppConfig   cfg;
    ParseResult pr = parse_args(argc, argv, cfg);
    if (pr.help_requested) return 0;
    if (pr.invalid_args) return 2;

    // ---- Init application logger (system-logging spec) --------------------
    // Main app defaults: write a daily-rotated file under /var/log/face-cabin
    // (falls back to ./logs if that isn't writable). --log-level / --log-dir
    // and FACE_CABIN_LOG_* env override; CLI > env > default.
    {
        LogConfig def;
        def.to_file = true;
        def.dir     = "/var/log/face-cabin";
        Logger::instance().init(resolve_log_config(argc, argv, def));
    }
    std::signal(SIGINT, SIG_IGN);
    std::signal(SIGTERM, on_signal);

    const bool use_tracker = (cfg.person_model_path != nullptr);

    // ---- 1) Open camera ---------------------------------------------------
    cv::VideoCapture cap;
    bool             is_stream = (cfg.custom_pipeline != nullptr) ||
                     (cfg.source_url != nullptr && is_stream_source(cfg.source_url));

    // ---- Resolve cabin runtime config (spec cabin-runtime-config) --------
    // Operational mode (--resident-db) reads Nhóm A config from the cabins
    // table; precedence CLI > DB > default. Dev mode (--face-db only) keeps the
    // pure CLI>default path. A custom --gst-pipeline stays CLI-only (Nhóm C).
    const bool  operational = (cfg.recog_model_path && cfg.resident_db_path);
    CabinConfig eff; // effective resolved config
    eff.gst_latency_ms   = cfg.gst_latency_ms;
    eff.match_thr        = cfg.match_threshold;
    eff.confirm_streak   = cfg.confirm_streak;
    eff.cooldown_ms      = cfg.cooldown_ms;
    eff.unknown_after_ms = cfg.unknown_after_ms;
    eff.reconnect_min_ms = cfg.reconnect_min_ms;
    eff.reconnect_max_ms = cfg.reconnect_max_ms;
    bool cabin_resolved  = false;

    if (operational && cfg.custom_pipeline == nullptr) {
        // Read the cabins row via a short-lived read-only handle (no writer);
        // the operational DB is opened again below for load_active + logging.
        ResidentDB cfg_db;
        if (cfg_db.open(cfg.resident_db_path, "db/schema.sql", /*spawn_writer=*/false)) {
            CabinRow row = cfg_db.load_cabin(cfg.cabin_id);
            if (!row.found) {
                LOG_WARN("cfg", "cabin id=%d not in DB — using defaults", cfg.cabin_id);
            }
            CliOverrides cli;
            cli.has_source         = cfg.passed.source;
            cli.source_val         = cfg.source_url ? cfg.source_url : "";
            cli.has_gst_latency    = cfg.passed.gst_latency;
            cli.gst_latency_val    = cfg.gst_latency_ms;
            cli.has_match_thr      = cfg.passed.match_thr;
            cli.match_thr_val      = cfg.match_threshold;
            cli.has_confirm_streak = cfg.passed.confirm_streak;
            cli.confirm_streak_val = cfg.confirm_streak;
            cli.has_cooldown       = cfg.passed.cooldown;
            cli.cooldown_val       = cfg.cooldown_ms;
            cli.has_unknown_after  = cfg.passed.unknown_after;
            cli.unknown_after_val  = cfg.unknown_after_ms;
            cli.has_reconnect_min  = cfg.passed.reconnect_min;
            cli.reconnect_min_val  = cfg.reconnect_min_ms;
            cli.has_reconnect_max  = cfg.passed.reconnect_max;
            cli.reconnect_max_val  = cfg.reconnect_max_ms;

            CabinConfig def; // compile-in defaults
            eff            = resolve_cabin_config(cli, row, def);
            cabin_resolved = true;
            // Effective config summary + source, without logging RTSP credentials.
            LOG_INFO("cfg",
                     "cabin id=%d effective: stream=%d camera=%s match_thr=%.2f "
                     "confirm=%d cooldown=%.0f unknown=%.0f latency=%d reconnect=%d-%d "
                     "floors=%d-%d [src: %s]",
                     cfg.cabin_id, eff.use_stream ? 1 : 0,
                     eff.use_stream ? "configured(redacted)" : "usb", eff.match_thr,
                     eff.confirm_streak, eff.cooldown_ms, eff.unknown_after_ms, eff.gst_latency_ms,
                     eff.reconnect_min_ms, eff.reconnect_max_ms, eff.floors_min, eff.floors_max,
                     cfg.passed.source ? "cli" : (row.found ? "db" : "default"));
            cfg_db.close();
        } else {
            LOG_WARN("cfg", "cannot open resident DB to read cabin config — using CLI/defaults");
        }
    }

    // If the cabin config resolved a stream URL (from DB or CLI), that decides
    // stream mode. Otherwise fall back to the original CLI-based detection.
    if (cabin_resolved) {
        is_stream = eff.use_stream || (cfg.custom_pipeline != nullptr);
    }

    // Build a reusable camera config so the capture thread can reopen the
    // source on its own if it drops (RTSP reconnect).
    CamConfig cam_cfg;
    cam_cfg.is_stream      = is_stream;
    cam_cfg.cam_id         = cfg.cam_id;
    cam_cfg.cam_w          = CAM_W;
    cam_cfg.cam_h          = CAM_H;
    cam_cfg.cam_fps        = 30;
    cam_cfg.backoff_min_ms = eff.reconnect_min_ms;
    cam_cfg.backoff_max_ms = eff.reconnect_max_ms;
    if (is_stream) {
        // Priority: a custom CLI pipeline (dev) wins; else the resolved stream
        // URL (cabin DB or CLI --source) via build_gst_pipeline; else the raw
        // CLI source (dev --face-db mode).
        if (cfg.custom_pipeline) {
            cam_cfg.pipeline = std::string(cfg.custom_pipeline);
        } else if (cabin_resolved && eff.use_stream) {
            cam_cfg.pipeline = build_gst_pipeline(eff.rtsp_url, eff.gst_latency_ms);
        } else {
            cam_cfg.pipeline = build_gst_pipeline(cfg.source_url, cfg.gst_latency_ms);
        }
        LOG_INFO("cam", "GStreamer pipeline configured (redacted, custom=%d, latency_ms=%d)",
                 cfg.custom_pipeline ? 1 : 0,
                 cabin_resolved ? eff.gst_latency_ms : cfg.gst_latency_ms);
    }

    bool cam_ready = open_capture(cap, cam_cfg);
    if (!cam_ready) {
        if (is_stream) {
            // Stream not up yet (network/camera still booting). Don't die —
            // let the capture thread keep retrying with backoff so a cabin
            // started before its RTSP source recovers on its own.
            LOG_WARN("cam",
                     "stream not available yet — capture thread will "
                     "keep reconnecting (backoff %d-%d ms)",
                     cfg.reconnect_min_ms, cfg.reconnect_max_ms);
        } else {
            LOG_ERROR("cam", "cannot open /dev/video%d", cfg.cam_id);
            return 1;
        }
    } else {
        LOG_INFO("cam", "%dx%d @ %.1f FPS (%s)", (int)cap.get(cv::CAP_PROP_FRAME_WIDTH),
                 (int)cap.get(cv::CAP_PROP_FRAME_HEIGHT), cap.get(cv::CAP_PROP_FPS),
                 is_stream ? "GStreamer" : "V4L2 MJPG");
    }

    EventVideoRecorderConfig recorder_config;
    recorder_config.output_dir    = cfg.record_dir ? cfg.record_dir : "";
    recorder_config.fps           = cfg.record_fps;
    recorder_config.pre_roll_ms   = cfg.record_pre_ms;
    recorder_config.empty_stop_ms = cfg.record_empty_ms;
    recorder_config.output_width  = cfg.record_width;
    recorder_config.cabin_id      = cfg.cabin_id;
    EventVideoRecorder event_recorder(std::move(recorder_config));

    FrameSlot   slot;
    std::thread cap_th(capture_worker, &cap, &slot, cam_cfg, &event_recorder);
    LOG_INFO("cam", "capture thread started (reconnect backoff %d-%d ms)", cfg.reconnect_min_ms,
             cfg.reconnect_max_ms);

    // ---- 2) Init NPU. Load recog -> scrfd -> yolo (person detect last)
    //         This order minimizes NBG resource conflict on some models.
    awnn_init();

    auto shutdown_capture = [&]() {
        {
            std::lock_guard<std::mutex> lk(slot.mtx);
            slot.stop = true;
        }
        slot.cv_new.notify_all();
        if (cap_th.joinable()) cap_th.join();
        cap.release();
    };

    FaceRecognizer* recognizer = nullptr;
    FaceDB          face_db;
    bool            recog_enabled = false;

    // Resident-DB (operational) mode plumbing. When resident_db_path is set,
    // matching goes through MatchEngine (multi-embedding) instead of the .fdb
    // FaceDB, interaction sessions are tracked, and match_events are logged.
    ResidentDB              resident_db;
    ResidentCatalogReloader catalog_reloader;
    MatchEngine             match_engine;
    InteractionManager      interaction;
    std::atomic<bool>       register_capture_enabled{
        (cfg.traffic_db_path != nullptr && cfg.traffic_db_path[0] != '\0') ||
        (cfg.iot_ws != nullptr && cfg.iot_ws[0] != '\0')};
    std::atomic<bool>                     traffic_capture_enabled{false};
    RegisterInbox                         register_inbox(256);
    FloorDecisionInbox                    floor_decision_inbox;
    std::unique_ptr<EdgeClient>           edge;       // nullptr unless --edge-socket given
    std::unique_ptr<SocketIoClient>       iot_socket; // async direct floor command client
    std::shared_ptr<FloorCallCoordinator> floor_calls;
    std::atomic<std::uint16_t>            door_register{0};
    std::atomic<double>                   door_received_ms{-1.0};
    std::atomic<std::uint64_t>            door_session{0};
    std::map<int64_t, Resident>           resident_by_id; // id -> metadata for overlay
    bool                                  use_resident_db = false;
    ResidentSelfEnroller                  self_enroller;
    std::map<int, double>                 resident_sample_probe_ms;
    TrackRecogConfig                      track_recog_cfg;
    track_recog_cfg.match_margin          = cfg.match_margin;
    track_recog_cfg.min_confirm_hits      = cfg.min_confirm_hits;
    TrackRecogAccumulator                 recog_acc(track_recog_cfg);
    std::string                           resident_cabin_faces_dir;

    if (cfg.recog_model_path) {
        recognizer = new FaceRecognizer(cfg.recog_model_path, cfg.recog_dim, cfg.recog_rgb);
        if (!recognizer->model_loaded()) {
            LOG_ERROR("recog", "failed to load model %s", cfg.recog_model_path);
            delete recognizer;
            awnn_uninit();
            shutdown_capture();
            return 2;
        }
        LOG_INFO("recog", "loaded %s (dim=%d, rgb=%d)", cfg.recog_model_path, cfg.recog_dim,
                 cfg.recog_rgb ? 1 : 0);

        // Prefer the operational SQLite path when --resident-db is given.
        if (cfg.resident_db_path) {
            const std::string db_str(cfg.resident_db_path);
            const std::size_t slash = db_str.find_last_of('/');
            resident_cabin_faces_dir =
                (slash == std::string::npos ? std::string(".") : db_str.substr(0, slash)) +
                "/resident_cabin_faces";
            if (!resident_db.open(cfg.resident_db_path)) {
                LOG_ERROR("db", "failed to open resident DB %s", cfg.resident_db_path);
                delete recognizer;
                awnn_uninit();
                shutdown_capture();
                return 2;
            }
            size_t loaded_resident_count  = 0;
            size_t loaded_embedding_count = 0;
            if (cfg.resident_reload_ms > 0) {
                std::string reload_error;
                if (!catalog_reloader.open(cfg.resident_db_path, cfg.recog_dim,
                                           cfg.resident_reload_ms, now_ms(), reload_error)) {
                    LOG_ERROR("db-reload", "catalog reader startup failed error=%s",
                              reload_error.c_str());
                    resident_db.close();
                    delete recognizer;
                    awnn_uninit();
                    shutdown_capture();
                    return 2;
                }
                ResidentCatalogCandidate initial;
                auto result = catalog_reloader.poll(now_ms(), initial, reload_error);
                if (result != ResidentCatalogReloader::PollResult::Reloaded) {
                    LOG_ERROR("db-reload", "initial catalog load failed error=%s",
                              reload_error.empty() ? "unexpected_poll_result"
                                                   : reload_error.c_str());
                    catalog_reloader.close();
                    resident_db.close();
                    delete recognizer;
                    awnn_uninit();
                    shutdown_capture();
                    return 2;
                }
                loaded_resident_count  = initial.fingerprint.resident_count;
                loaded_embedding_count = initial.fingerprint.embedding_count;
                match_engine           = std::move(initial.matcher);
                resident_by_id         = std::move(initial.resident_by_id);
                catalog_reloader.accept(initial);
                LOG_INFO("db-reload", "enabled interval_ms=%d generation=%llu",
                         cfg.resident_reload_ms, (unsigned long long)catalog_reloader.generation());
            } else {
                std::vector<Resident>     residents;
                std::vector<EmbeddingRow> embeddings;
                if (!resident_db.load_active(residents, embeddings)) {
                    LOG_ERROR("db", "load_active failed on %s", cfg.resident_db_path);
                    resident_db.close();
                    delete recognizer;
                    awnn_uninit();
                    shutdown_capture();
                    return 2;
                }
                // Legacy reload-disabled path keeps the startup dimension check.
                if (!embeddings.empty()) {
                    int db_dim = (int)embeddings.front().vector.size();
                    if (db_dim != cfg.recog_dim) {
                        LOG_ERROR("db",
                                  "embedding dim mismatch: DB has %d-D vectors "
                                  "but --recog-dim=%d. All matches would fail. "
                                  "Re-run with --recog-dim %d or re-enroll.",
                                  db_dim, cfg.recog_dim, db_dim);
                        resident_db.close();
                        delete recognizer;
                        awnn_uninit();
                        shutdown_capture();
                        return 2;
                    }
                }
                match_engine.build(embeddings, cfg.recog_dim);
                if (!embeddings.empty() && match_engine.vector_count() == 0) {
                    LOG_ERROR("db",
                              "no embeddings loaded into matcher despite %zu "
                              "rows in DB — check embedding dim consistency",
                              embeddings.size());
                }
                for (const auto& r : residents)
                    resident_by_id[r.id] = r;
                loaded_resident_count  = residents.size();
                loaded_embedding_count = embeddings.size();
                LOG_INFO("db-reload", "disabled interval_ms=0");
            }

            InteractionConfig icfg;
            icfg.confirm_streak   = eff.confirm_streak;
            icfg.cooldown_ms      = eff.cooldown_ms;
            icfg.unknown_after_ms = eff.unknown_after_ms;
            interaction.set_config(icfg);

            use_resident_db = true;
            LOG_INFO("db", "loaded %zu residents, %zu embeddings (dim=%d)", loaded_resident_count,
                     loaded_embedding_count, cfg.recog_dim);
            LOG_INFO("db",
                     "cabin_id=%d confirm_streak=%d cooldown_ms=%.0f "
                     "unknown_after_ms=%.0f",
                     cfg.cabin_id, eff.confirm_streak, eff.cooldown_ms, eff.unknown_after_ms);
            if (match_engine.vector_count() == 0) {
                LOG_WARN("db", "no embeddings loaded — everyone will be unknown");
            }

            // ---- Edge Core UDS client (spec edge-core-uds, đợt a) --------
            // Only when --edge-socket is given; otherwise EdgeClient stays off
            // (no thread, no socket) — no regression.
            if (cfg.edge_socket && cfg.edge_socket[0]) {
                EdgeConfig ec;
                ec.socket_path      = cfg.edge_socket;
                ec.cabin_id         = cfg.cabin_id;
                ec.reconnect_min_ms = eff.reconnect_min_ms; // reuse CabinConfig backoff
                ec.reconnect_max_ms = eff.reconnect_max_ms;
                edge                = std::make_unique<EdgeClient>(ec);
                if (!edge->start()) {
                    LOG_WARN("edge", "EdgeClient start failed; disabled");
                    edge.reset();
                } else {
                    LOG_INFO("edge", "EdgeClient -> %s (cabin_id=%d)", cfg.edge_socket,
                             cfg.cabin_id);
                }
            }

            // Direct floor-call channel. Socket I/O and ack handling stay off the
            // inference thread; confirmed outcomes only enqueue a home_floor value.
            if (cfg.iot_ws && cfg.iot_ws[0]) {
                SocketIoConfig sc;
                sc.endpoint                    = cfg.iot_ws;
                sc.device_code                 = cfg.iot_device_code;
                sc.floor_address               = cfg.iot_floor_address;
                sc.request_id                  = cfg.iot_request_id;
                sc.reconnect_min_ms            = eff.reconnect_min_ms;
                sc.reconnect_max_ms            = eff.reconnect_max_ms;
                sc.command_max_age_ms          = cfg.floor_command_ttl_ms;
                sc.ack_timeout_ms              = cfg.floor_ack_timeout_ms;
                const bool has_iot_ws          = (cfg.iot_ws && cfg.iot_ws[0]);
                const bool subscribe_registers = has_iot_ws || (cfg.traffic_db_path != nullptr &&
                                                                cfg.traffic_db_path[0] != '\0');
                sc.subscribe_door              = cfg.adaptive_inference && use_tracker;
                sc.subscribe_registers         = subscribe_registers;
                iot_socket                     = std::make_unique<SocketIoClient>(std::move(sc));
                if (cfg.adaptive_inference && use_tracker) {
                    iot_socket->set_door_callback([&](const DoorRegisterSample& sample) {
                        const auto current_session = iot_socket->session();
                        if (sample.has_value) {
                            door_register.store(sample.value);
                            door_session.store(current_session);
                        }
                        if (door_session.load() == current_session && current_session != 0)
                            door_received_ms.store(now_ms());
                    });
                }
                if (subscribe_registers) {
                    iot_socket->set_register_callback([&](const std::string& message,
                                                          std::uint64_t      session,
                                                          double             received_ms) {
                        if (register_capture_enabled.load()) {
                            register_inbox.push(RawRegisterPacket{message, session, received_ms});
                        }
                    });
                }
                if (!iot_socket->start()) {
                    LOG_WARN("socketio",
                             "invalid Socket.IO floor-call configuration; client disabled");
                    iot_socket.reset();
                } else {
                    FloorCallConfig fc;
                    fc.cabin_id               = cfg.cabin_id;
                    fc.floors_min             = eff.floors_min;
                    fc.floors_max             = eff.floors_max;
                    fc.session_empty_ms       = cfg.floor_session_empty_ms;
                    fc.max_commands_per_visit = cfg.floor_max_commands_per_visit;
                    fc.request_id_prefix      = cfg.iot_request_id;
                    floor_calls               = std::make_shared<FloorCallCoordinator>(
                        fc, [&socket = iot_socket](const FloorCallCommand& command) {
                            return socket && socket->enqueue_floor(SocketIoFloorCommand{
                                                 command.request_id, command.floor, command.value});
                        });
                    floor_calls->set_decision_callback([&](const FloorCallDecision& d) {
                        LOG_INFO("floor-call",
                                 "visit_id=%llu request_id=%s resident_id=%lld floor=%d "
                                 "state=%s reason=%s",
                                 (unsigned long long)d.visit_id, d.request_id.c_str(),
                                 (long long)d.resident_id, d.floor, floor_call_state_name(d.state),
                                 d.reason.empty() ? "-" : d.reason.c_str());
                        if (traffic_capture_enabled.load()) {
                            floor_decision_inbox.push(TimestampedFloorDecision{d, now_ms()});
                        }
                    });
                    std::weak_ptr<FloorCallCoordinator> floor_calls_weak = floor_calls;
                    iot_socket->set_status_callback(
                        [floor_calls_weak](const SocketIoCommandResult& result) {
                            if (const auto calls = floor_calls_weak.lock()) {
                                FloorCallState state = FloorCallState::AckedError;
                                switch (result.state) {
                                case SocketIoCommandState::Sent:
                                    state = FloorCallState::Sent;
                                    break;
                                case SocketIoCommandState::AckedSuccess:
                                    state = FloorCallState::AckedSuccess;
                                    break;
                                case SocketIoCommandState::AckedDuplicate:
                                    state = FloorCallState::AckedDuplicate;
                                    break;
                                case SocketIoCommandState::AckedError:
                                    state = FloorCallState::AckedError;
                                    break;
                                case SocketIoCommandState::Expired:
                                    state = FloorCallState::Expired;
                                    break;
                                case SocketIoCommandState::Ambiguous:
                                    state = FloorCallState::Ambiguous;
                                    break;
                                }
                                const std::string reason = result.code.empty()
                                                               ? result.message
                                                               : result.code + ":" + result.message;
                                calls->on_transport_state(result.request_id, state, reason);
                            }
                        });
                    LOG_INFO("socketio", "direct floor-call client enabled address=%s",
                             cfg.iot_floor_address);
                }
            }
        } else if (cfg.face_db_path && face_db.load(cfg.face_db_path)) {
            LOG_INFO("recog", "loaded .fdb %s: %zu identities, dim=%d", cfg.face_db_path,
                     face_db.size(), face_db.dim());
            LOG_WARN("recog", ".fdb is TEST/DEV mode (no floor/language/audit); "
                              "use --resident-db for real cabin operation");
        } else if (cfg.face_db_path) {
            LOG_WARN("recog", "cannot load .fdb %s — matching disabled", cfg.face_db_path);
        } else {
            LOG_INFO("recog", "no --face-db / --resident-db given — matching disabled");
        }
        recog_enabled = true;
    }

    Awnn_Context_t* det_ctx = awnn_create(cfg.det_model_path);
    if (!det_ctx) {
        LOG_ERROR("npu", "awnn_create failed for face detection model %s", cfg.det_model_path);
        delete recognizer;
        awnn_uninit();
        shutdown_capture();
        return 2;
    }
    LOG_INFO("detect", "loaded %s (input=%dx%d)", cfg.det_model_path, NPU_INPUT_W, NPU_INPUT_H);
    ScrfdDecoder scrfd;
    if (!scrfd.init(det_ctx, NPU_INPUT_W)) {
        LOG_ERROR("detect", "scrfd init failed");
        delete recognizer;
        awnn_destroy(det_ctx);
        awnn_uninit();
        shutdown_capture();
        return 3;
    }

    Awnn_Context_t*                yolo_ctx = nullptr;
    YoloDecoder                    yolo;
    std::unique_ptr<PersonTracker> tracker;
    if (use_tracker) {
        yolo_ctx = awnn_create(cfg.person_model_path);
        if (!yolo_ctx) {
            LOG_ERROR("npu", "awnn_create failed for person model %s", cfg.person_model_path);
            delete recognizer;
            awnn_destroy(det_ctx);
            awnn_uninit();
            shutdown_capture();
            return 4;
        }
        LOG_INFO("yolo", "loaded %s", cfg.person_model_path);
        if (!yolo.init(yolo_ctx, NPU_INPUT_W)) {
            LOG_ERROR("yolo", "init failed");
            delete recognizer;
            awnn_destroy(yolo_ctx);
            awnn_destroy(det_ctx);
            awnn_uninit();
            shutdown_capture();
            return 4;
        }
        TrackerConfig tracker_config;
        tracker_config.high_threshold   = cfg.person_thr;
        tracker_config.low_threshold    = cfg.person_low_thr;
        tracker_config.primary_iou_gate = cfg.track_iou;
        tracker_config.lost_timeout_ms  = cfg.track_lost_ms;
        tracker = make_person_tracker(cfg.tracker_mode, tracker_config, cfg.track_max_miss,
                                      cfg.recog_retry);
        LOG_INFO("track",
                 "mode=%s high=%.2f low=%.2f decode=%.2f iou=%.2f grace_ms=250 grace_updates=2 "
                 "lost_ms=%d confirm=3 conflict_recovery=%s person_every=%d",
                 cfg.tracker_mode == TrackerMode::Byte ? "byte" : "greedy", cfg.person_thr,
                 cfg.person_low_thr, cfg.person_decode_threshold(), cfg.track_iou,
                 cfg.track_lost_ms, cfg.track_conflict_recovery ? "true" : "false",
                 cfg.person_every);
    } else {
        LOG_INFO("track", "disabled (no --person-model). SCRFD-only pipeline.");
    }

    // SOS-1 / occupancy-guard thresholds: struct defaults < --sos1-config JSON < CLI.
    Sos1Config sos1_cfg;
    if (cfg.sos1_config_path && cfg.sos1_config_path[0]) {
        std::string sos1_error;
        if (!load_sos1_config(cfg.sos1_config_path, sos1_cfg, sos1_error)) {
            LOG_ERROR("sos1", "config load failed: %s; using built-in defaults",
                      sos1_error.c_str());
            sos1_cfg = Sos1Config{};
        }
    }
    if (cfg.pet_alone_hold_s > 0.0) sos1_cfg.pet.alone_hold_s = cfg.pet_alone_hold_s;
    if (cfg.pet_alone_enable >= 0) sos1_cfg.pet.enable = cfg.pet_alone_enable == 1;
    {
        std::string sos1_error;
        if (!validate_sos1_config(sos1_cfg, sos1_error)) {
            LOG_ERROR("sos1", "invalid config after CLI overrides: %s; using built-in defaults",
                      sos1_error.c_str());
            sos1_cfg = Sos1Config{};
        }
    }
    const int occupancy_max_count =
        resolve_max_count(sos1_cfg.occupancy, cfg.traffic_cabin_capacity);

    std::unique_ptr<OccupancyStateHolder> occupancy_holder;
    std::unique_ptr<OccupancyCounter>     occupancy_counter;
    if (tracker && cfg.occupancy_config_path && cfg.occupancy_config_path[0]) {
        OccupancyConfig occupancy_config;
        std::string     occupancy_error;
        if (!load_occupancy_config(cfg.occupancy_config_path, occupancy_config, occupancy_error)) {
            LOG_WARN("occupancy", "config load failed: %s", occupancy_error.c_str());
        } else {
            const int effective_max_count = (occupancy_config.max_occupancy > 0)
                                                ? occupancy_config.max_occupancy
                                                : occupancy_max_count;
            occupancy_holder =
                std::make_unique<OccupancyStateHolder>(resolve_occupancy_state_path(cfg));
            OccupancyLoadStatus load_status = OccupancyLoadStatus::Loaded;
            occupancy_holder->set_max_count(effective_max_count);
            occupancy_holder->load(occupancy_error, &load_status);
            const OccupancyState  initial = occupancy_holder->get();
            OccupancyStateHolder* holder  = occupancy_holder.get();
            occupancy_counter             = std::make_unique<OccupancyCounter>(
                std::move(occupancy_config), initial,
                [holder](int count, OccupancyConfidence confidence) {
                    holder->request_save(count, confidence);
                },
                [](int track_id, int old_side, int new_side, bool in_zone,
                   bool initialized_from_first) {
                    LOG_DEBUG("occupancy-track", "track=%d side=%d->%d zone=%d first=%d", track_id,
                              old_side, new_side, in_zone ? 1 : 0, initialized_from_first ? 1 : 0);
                },
                OccupancyLimits{effective_max_count});
            LOG_INFO("occupancy", "enabled mode=%s count=%d confidence=%s max_count=%d",
                     occupancy_counter->config().is_line_mode() ? "line" : "zone",
                     occupancy_counter->count(),
                     occupancy_counter->confidence() == OccupancyConfidence::Certain ? "certain"
                                                                                     : "uncertain",
                     occupancy_counter->max_count());
            // Persist the sanitized restore (R7.3/R7.4) right away.
            occupancy_holder->request_save(occupancy_counter->count(),
                                           occupancy_counter->confidence());
        }
    }

    // SOS-2 fall detection (person boxes + ByteTrack, no extra model). Thresholds:
    // struct defaults < --fall-config JSON < CLI. Needs the person tracker.
    FallConfig fall_cfg;
    if (cfg.fall_config_path && cfg.fall_config_path[0]) {
        std::string fall_error;
        if (!load_fall_config(cfg.fall_config_path, fall_cfg, fall_error)) {
            LOG_ERROR("fall", "config load failed: %s; using built-in defaults",
                      fall_error.c_str());
            fall_cfg = FallConfig{};
        }
    }
    if (cfg.fall_enable >= 0) fall_cfg.enable = cfg.fall_enable == 1;
    if (cfg.fall_stop_hold_s > 0.0) fall_cfg.stop_hold_s = cfg.fall_stop_hold_s;
    {
        std::string fall_error;
        if (!validate_fall_config(fall_cfg, fall_error)) {
            LOG_ERROR("fall", "invalid config after CLI overrides: %s; using built-in defaults",
                      fall_error.c_str());
            fall_cfg = FallConfig{};
        }
    }
    std::unique_ptr<FallDetector> fall_detector;
    if (tracker && fall_cfg.enable) {
        fall_detector = std::make_unique<FallDetector>(fall_cfg, cfg.cabin_id);
        LOG_INFO("fall",
                 "enabled (trip-based: report only after a trip, once the cabin has stopped) "
                 "stop_hold_s=%.0f min_run_s=%.1f low_hold_s=%.1f signal_max_age_s=%.0f "
                 "sample_interval_ms=%.0f",
                 fall_cfg.stop_hold_s, fall_cfg.min_run_s, fall_cfg.low_hold_s,
                 fall_cfg.signal_max_age_s, fall_cfg.min_sample_interval_ms);
        // The trip signal needs the register stream. The Socket.IO client is normally created
        // further up, inside the recognition/resident branch; a fall-only run (person model, no
        // face recognition) gets its own register-only client here, so the detector does not
        // depend on the face stack to see the elevator.
        if (!iot_socket && cfg.iot_ws && cfg.iot_ws[0]) {
            SocketIoConfig sc;
            sc.endpoint            = cfg.iot_ws;
            sc.device_code         = cfg.iot_device_code;
            sc.floor_address       = cfg.iot_floor_address;
            sc.request_id          = cfg.iot_request_id;
            sc.reconnect_min_ms    = eff.reconnect_min_ms;
            sc.reconnect_max_ms    = eff.reconnect_max_ms;
            sc.subscribe_door      = false;
            sc.subscribe_registers = true;
            iot_socket             = std::make_unique<SocketIoClient>(std::move(sc));
            iot_socket->set_register_callback([&](const std::string& message, std::uint64_t session,
                                                  double received_ms) {
                if (register_capture_enabled.load()) {
                    register_inbox.push(RawRegisterPacket{message, session, received_ms});
                }
            });
            if (!iot_socket->start()) {
                LOG_WARN("fall", "register-only Socket.IO client failed to start");
                iot_socket.reset();
            } else {
                LOG_INFO("fall", "register-only Socket.IO client enabled (no floor calls)");
            }
        }
        // Say what is really there, not what the command line asked for.
        if (!iot_socket) {
            LOG_WARN("fall", "no Socket.IO register client (needs --iot-ws): no trip can be "
                             "witnessed, so no fall will be reported");
        }
    } else if (fall_cfg.enable && cfg.fall_config_path) {
        LOG_WARN("fall", "disabled: needs --person-model for person tracking");
    }
    CabinStatusSignal cabin_status(cfg.elevator_slave, fall_cfg.signal_max_age_s * 1000.0);

    bool                                  traffic_enabled     = false;
    const std::string                     traffic_session_hex = make_session_hex();
    std::unique_ptr<ElevatorStateTracker> elevator_state;
    std::unique_ptr<CallTracker>          call_tracker;
    std::unique_ptr<TripAssembler>        trip_assembler;
    std::unique_ptr<TrafficLogWriter>     traffic_writer;

    if (cfg.traffic_db_path && cfg.traffic_db_path[0]) {
        if (!occupancy_counter) {
            LOG_WARN("traffic", "occupancy disabled — traffic module disabled");
        } else {
            const int secondary_slave = (cfg.elevator_slave == 2) ? 1 : 2;
            if (!cfg.iot_ws || !cfg.iot_ws[0]) {
                LOG_WARN("traffic", "Socket.IO disabled (--iot-ws not set) — floors will be NULL "
                                    "(floor_unknown)");
            }

            ElevatorStateConfig ec;
            ec.device_code     = cfg.iot_device_code ? cfg.iot_device_code : "";
            ec.cabin_id        = cfg.cabin_id;
            ec.primary_slave   = cfg.elevator_slave;
            ec.secondary_slave = secondary_slave;
            ec.floor_min       = cfg.traffic_floor_min;
            ec.floor_max       = cfg.traffic_floor_max;
            ec.run_timeout_ms  = static_cast<double>(cfg.traffic_run_timeout_ms);
            ec.session_hex     = traffic_session_hex;
            elevator_state     = std::make_unique<ElevatorStateTracker>(std::move(ec));

            CallTrackerConfig cc;
            cc.cabin_id           = cfg.cabin_id;
            cc.primary_slave      = cfg.elevator_slave;
            cc.secondary_slave    = secondary_slave;
            cc.floor_min          = cfg.traffic_floor_min;
            cc.floor_max          = cfg.traffic_floor_max;
            cc.floor_tolerance_ms = static_cast<double>(cfg.traffic_floor_tolerance_ms);
            cc.call_confirm_ms    = static_cast<double>(cfg.traffic_call_confirm_ms);
            cc.session_hex        = traffic_session_hex;
            call_tracker          = std::make_unique<CallTracker>(std::move(cc));

            TripAssemblerConfig tc;
            tc.cabin_id           = cfg.cabin_id;
            tc.slave              = cfg.elevator_slave;
            tc.visitor_reid       = cfg.traffic_visitor_reid;
            tc.save_faces         = cfg.traffic_save_faces;
            tc.floor_tolerance_ms = static_cast<double>(cfg.traffic_floor_tolerance_ms);
            tc.cabin_capacity = (occupancy_counter->max_count() > 0)
                                    ? occupancy_counter->max_count()
                                    : cfg.traffic_cabin_capacity;
            tc.session_hex        = traffic_session_hex;
            trip_assembler        = std::make_unique<TripAssembler>(std::move(tc));

            TrafficLogWriterConfig wc;
            wc.db_path                 = cfg.traffic_db_path;
            wc.schema_sql_path         = "db/traffic_schema.sql";
            wc.session_key             = traffic_session_hex;
            wc.session_started_wall_ms = wall_now_ms();
            wc.cabin_id                = cfg.cabin_id;
            wc.elevator_slave          = cfg.elevator_slave;
            wc.recog_dim               = cfg.recog_dim;
            wc.visitor_reid            = cfg.traffic_visitor_reid;
            wc.save_faces              = cfg.traffic_save_faces;
            wc.traffic_retention_days  = cfg.traffic_retention_days;
            wc.visitor_retention_days  = cfg.visitor_retention_days;
            wc.face_retention_days     = cfg.face_retention_days;
            wc.min_free_mb             = cfg.traffic_min_free_mb;
            traffic_writer             = std::make_unique<TrafficLogWriter>(std::move(wc));

            if (!traffic_writer->start()) {
                LOG_ERROR("traffic", "TrafficLogWriter startup failed — disabling traffic module");
                traffic_writer.reset();
                trip_assembler.reset();
                call_tracker.reset();
                elevator_state.reset();
            } else {
                traffic_enabled = true;
                LOG_INFO("traffic",
                         "enabled session=%s slave=%d secondary=%d visitor_reid=%d save_faces=%d "
                         "floors=%d-%d tol_ms=%d",
                         traffic_session_hex.c_str(), cfg.elevator_slave, secondary_slave,
                         cfg.traffic_visitor_reid ? 1 : 0, static_cast<int>(cfg.traffic_save_faces),
                         cfg.traffic_floor_min, cfg.traffic_floor_max,
                         cfg.traffic_floor_tolerance_ms);
            }
        }
    }
    traffic_capture_enabled.store(traffic_enabled);
    register_capture_enabled.store(traffic_enabled || (iot_socket != nullptr));

    SystemMetrics system_metrics("/home/orangepi/face_recog_app", 30000);
    if (occupancy_counter) {
        system_metrics.set_occupancy(occupancy_counter->count(),
                                     occupancy_counter->confidence() ==
                                         OccupancyConfidence::Uncertain);
    }
    system_metrics.start();

    // OCC-R8 visual-empty reconcile, OCC-R11 presence view and the SOS-1 rule.
    // The rule needs the counting zone (animal "in cabin") and the counter.
    // Shared bounded SOS event queue for SOS-1 (pet-alone) and SOS-2 (fall).
    std::unique_ptr<OccupancyGuard> occupancy_guard;
    std::unique_ptr<PetAloneRule>   pet_alone_rule;
    SosEventQueue                   sos_events(std::max<std::size_t>(
        32, static_cast<std::size_t>(std::max(1, sos1_cfg.pet.event_queue_capacity))));
    if (occupancy_counter) {
        occupancy_guard = std::make_unique<OccupancyGuard>(sos1_cfg.occupancy);
        if (sos1_cfg.pet.enable) {
            pet_alone_rule = std::make_unique<PetAloneRule>(
                sos1_cfg.pet, sos1_cfg.occupancy.empty_max_gap_ms, cfg.cabin_id);
        }
        LOG_INFO("sos1",
                 "occupancy guard max_count=%d empty_reconcile_s=%.1f empty_max_gap_ms=%.0f "
                 "idle_person_interval_ms=%.0f; pet_alone=%s hold_s=%.1f animal_thr=%.2f",
                 occupancy_max_count, sos1_cfg.occupancy.empty_reconcile_s,
                 sos1_cfg.occupancy.empty_max_gap_ms, sos1_cfg.occupancy.idle_person_interval_ms,
                 sos1_cfg.pet.enable ? "on" : "off", sos1_cfg.pet.alone_hold_s, cfg.animal_thr);
    } else if (sos1_cfg.pet.enable && cfg.sos1_config_path) {
        LOG_WARN("sos1", "pet_alone disabled: needs --occupancy-config and --person-model");
    }
    const auto publish_occupancy_diag = [&]() {
        if (!occupancy_counter) return;
        const OccupancyDiagnostics& d = occupancy_counter->diagnostics();
        SystemOccupancyDiag         snapshot;
        snapshot.in              = d.entries;
        snapshot.out             = d.exits;
        snapshot.unassigned_exit = d.unassigned_exits;
        snapshot.over_cap        = d.over_capacity_entries;
        snapshot.reconcile       = d.reconcile_visual_empty;
        system_metrics.set_occupancy_diag(snapshot);
    };
    publish_occupancy_diag();

    // ---- 3) Buffers + display --------------------------------------------
    std::vector<uint8_t> npu_input(NPU_INPUT_W * NPU_INPUT_H * 3);

    DisplaySlot disp_slot;
    std::thread disp_th;
    if (cfg.preview) {
        disp_th = std::thread(display_worker, "Face Recog A733", &disp_slot, &g_stop, &slot,
                              cfg.fullscreen);
        LOG_INFO("cam", "display thread started");
    } else {
        LOG_INFO("cam", "preview disabled (headless mode)");
    }

    std::vector<Detection> faces;
    std::vector<PersonDet> persons;
    std::vector<AnimalDet> animals;
    std::vector<float>     emb;
    faces.reserve(16);
    persons.reserve(16);
    animals.reserve(8);
    emb.reserve(cfg.recog_dim);

    // Animal (cat/dog) alert state. Rate-limited per species so a resident
    // pet lingering in frame does not flood the log; the alert channel to the
    // IoT team is still TBD, so for now we only emit an operational warning.
    constexpr double           kAnimalAlertCooldownMs = 3000.0;
    double                     last_cat_alert_ms      = -1e12;
    double                     last_dog_alert_ms      = -1e12;
    AnimalSnapshotWriterConfig animal_cfg;
    animal_cfg.output_dir  = (use_tracker && cfg.animal_dir) ? cfg.animal_dir : "";
    animal_cfg.crop_margin        = sos1_cfg.pet.snapshot_crop_margin;
    animal_cfg.max_crop_area_frac = sos1_cfg.pet.snapshot_max_area_frac;
    animal_cfg.max_crops          = sos1_cfg.pet.snapshot_max_crops;
    AnimalSnapshotWriter animal_writer(std::move(animal_cfg));
    animal_writer.start();
    // anh Sy 07/12: no image of people is stored. A snapshot is only taken when no person is in
    // the frame: nothing detected this run (the Byte tracker decodes down to person_low_thr) and
    // no live or recently lost track. The writer then keeps only the animal crop.
    auto frame_has_people = [&]() {
        return !animal_snapshot_allowed(persons.size(),
                                        tracker ? tracker->active_tracks().size() : 0);
    };
    std::uint64_t snapshots_skipped_people = 0;

    cv::Mat frame, aligned;
    double  fps                 = 0.0;
    int     frame_id            = 0;
    double  last_report         = now_ms();
    int     frames_since_report = 0;

    StageStat          s_cap, s_pre, s_yolo, s_scrfd, s_track, s_recog, s_draw, s_e2e;
    double             run_start = now_ms();
    uint64_t           last_seq  = 0;
    UiScale            ui; // computed lazily on first frame (preview only)
    bool               first_frame_ready        = false;
    double             last_reload_error_log_ms = -1e12;
    double             last_reg_invalid_warn_ms = -1e12;
    CabinFloorTracker  cabin_floor_tracker;
    SlaveRegisterState floor_call_reg_state;
    floor_call_reg_state.slave = cfg.elevator_slave;
    std::vector<RawRegisterPacket>        drained_reg_packets;
    std::vector<TimestampedFloorDecision> drained_floor_decisions;
    std::set<int>                         confirmed_track_ids;
    const bool                            adaptive =
        cfg.adaptive_inference && use_resident_db && use_tracker && cfg.iot_ws && cfg.iot_ws[0];
    DoorInferenceScheduler door_scheduler;
    // OCC-R9: keep YOLO alive at a low rate in Idle only when SOS-1 is enabled
    // or the counter still needs visual-empty reconcile; once 0/Certain with SOS-1
    // off, Idle rests at 0 Hz to keep Orange Pi thermals low.
    if (occupancy_counter) {
        const bool need_idle_yolo =
            (pet_alone_rule != nullptr) || occupancy_counter->needs_reconcile();
        door_scheduler.set_idle_person_interval_ms(
            need_idle_yolo ? sos1_cfg.occupancy.idle_person_interval_ms : 0.0);
    }
    DoorInferenceState     previous_door_state      = DoorInferenceState::Degraded;
    double                 next_reason_log_ms       = now_ms() + 60000.0;
    double                 next_sos_queue_log_ms    = now_ms() + 60000.0;
    std::uint64_t          last_reason_total        = 0;
    std::uint64_t          last_sos_pushed          = 0;
    bool                   door_state_logged        = false;
    double                 last_valid_frame_ms      = -1.0;
    double                 next_occupancy_update_ms = occupancy_counter ? now_ms() + 1000.0 : -1.0;
    OccupancySnapshot      occ_update;
    if (occupancy_counter) {
        occ_update.count      = occupancy_counter->count();
        occ_update.confidence = occupancy_counter->confidence();
    }
    std::uint64_t yolo_runs = 0, face_runs = 0, recog_runs = 0;
    LOG_INFO("scheduler", "door-gated inference=%s register=8472-2 bits=open:5,close:6",
             adaptive ? "enabled" : "disabled");

    auto process_elevator_step = [&](const ElevatorStepResult& step_res, double step_ts) {
        if (!traffic_enabled) return;
        const auto&          pstate = elevator_state->primary_state();
        const auto&          ptl    = elevator_state->primary_timeline();
        const auto&          stl    = elevator_state->secondary_timeline();
        const CallStepResult cres =
            call_tracker->on_step(pstate, ptl.state(), ptl.recent_stops(), stl.recent_stops(),
                                  step_res.gap_triggered, step_ts);
        trip_assembler->on_auto_call_confirmations(cres.auto_confirmations);
        trip_assembler->on_completed_calls(cres.completed_car_calls, cres.completed_hall_calls,
                                           step_ts);
        traffic_writer->enqueue_calls(cres);

        int                 dummy_invalid = 0;
        const std::uint16_t car_mask =
            pstate.valid
                ? filter_floor_mask(pstate.get(ElevatorReg::CAR_CALLS, 0), cfg.traffic_floor_min,
                                    cfg.traffic_floor_max, dummy_invalid)
                : 0;
        trip_assembler->on_car_calls_mask(car_mask, pstate.valid);

        const TripAssemblerOutput tout = trip_assembler->on_timeline_events(
            step_res.primary_events, occ_update.count, occ_update.confidence, step_ts);
        traffic_writer->enqueue_assembler_output(tout);
    };

    // SOS-2: the cabin signal is register 8480 (running | up | down) ONLY: its age is the age
    // of the last 8480 value, never of some other register message (see CabinStatusSignal).
    // One call per main-loop iteration, with or without a frame, so the trip clock, the stop
    // clock and the event-end timers advance in Idle and no-frame iterations too.
    constexpr double kFallTickMs   = 500.0; // longest the loop may sleep while fall is on
    double           next_fall_tick_ms = 0.0;
    auto run_fall_tick = [&](const std::vector<TrackView>* tracks, int frame_w, int frame_h,
                             double ts) {
        if (!fall_detector) return;
        next_fall_tick_ms = ts + kFallTickMs;
        const CabinSignals signals =
            cabin_status.signals(ts, iot_socket && iot_socket->connected(),
                                 iot_socket ? iot_socket->session() : 0);
        for (SosEvent& event : fall_detector->update(tracks, frame_w, frame_h, ts, signals)) {
            if (event.phase == SosEventPhase::Start) {
                // FALL-R4.4: no image is saved; point QA at the raw recording instead.
                LOG_INFO("fall", "start track=%d recording=%d", event.track_id,
                         event_recorder.recording() ? 1 : 0);
            }
            sos_events.push(std::move(event));
        }
    };
    double next_fall_stats_log_ms = now_ms() + 60000.0;

    auto drain_traffic_inputs = [&](double step_ts) {
        if (!traffic_enabled && !iot_socket) return;
        const bool sock_conn = iot_socket && iot_socket->connected();
        if (!sock_conn) {
            cabin_status.reset();
            cabin_floor_tracker.reset();
            floor_call_reg_state       = SlaveRegisterState{};
            floor_call_reg_state.slave = cfg.elevator_slave;
        }
        bool overflowed = false;
        register_inbox.drain(drained_reg_packets, overflowed);
        const std::string expected_code = cfg.iot_device_code ? cfg.iot_device_code : "";
        for (const auto& pkt : drained_reg_packets) {
            RegisterUpdate upd;
            if (!parse_conn_data_message(pkt.message, expected_code, pkt.received_ms, pkt.session,
                                         upd)) {
                continue;
            }
            if (upd.invalid_values > 0 && pkt.received_ms - last_reg_invalid_warn_ms >= 5000.0) {
                LOG_WARN("traffic", "ignored %d invalid register value(s) in CONN_DATA",
                         upd.invalid_values);
                last_reg_invalid_warn_ms = pkt.received_ms;
            }
            cabin_status.on_registers(upd.values, upd.received_ms, upd.session,
                                      iot_socket ? iot_socket->session() : 0);
            bool touched_primary = false;
            for (const auto& entry : upd.values) {
                if (entry.slave == cfg.elevator_slave) {
                    floor_call_reg_state.regs[entry.reg] = entry.value;
                    floor_call_reg_state.valid           = true;
                    floor_call_reg_state.session         = upd.session;
                    floor_call_reg_state.last_message_ms = upd.received_ms;
                    touched_primary                      = true;
                }
            }
            if (touched_primary && floor_call_reg_state.valid) {
                int        cur_floor = -1;
                const bool has_floor =
                    floor_call_reg_state.has(ElevatorReg::FLOOR) &&
                    decode_floor_8465(floor_call_reg_state.get(ElevatorReg::FLOOR), eff.floors_min,
                                      eff.floors_max, cur_floor);
                bool status_up   = false;
                bool status_down = false;
                if (floor_call_reg_state.has(ElevatorReg::STATUS)) {
                    const StatusRegister8480 st =
                        decode_status_8480(floor_call_reg_state.get(ElevatorReg::STATUS));
                    status_up   = st.up;
                    status_down = st.down;
                }
                int        dummy_invalid = 0;
                const bool has_hall_up   = floor_call_reg_state.has(ElevatorReg::HALL_CALLS_UP);
                const std::uint16_t hall_up =
                    has_hall_up
                        ? filter_floor_mask(floor_call_reg_state.get(ElevatorReg::HALL_CALLS_UP),
                                            eff.floors_min, eff.floors_max, dummy_invalid)
                        : 0;
                const bool has_hall_down = floor_call_reg_state.has(ElevatorReg::HALL_CALLS_DOWN);
                const std::uint16_t hall_down =
                    has_hall_down
                        ? filter_floor_mask(floor_call_reg_state.get(ElevatorReg::HALL_CALLS_DOWN),
                                            eff.floors_min, eff.floors_max, dummy_invalid)
                        : 0;
                cabin_floor_tracker.update(has_floor, cur_floor, status_up, status_down, hall_up,
                                           has_hall_up, hall_down, has_hall_down, pkt.received_ms);
            }
            if (traffic_enabled) {
                const ElevatorStepResult step_res = elevator_state->apply_update(upd);
                process_elevator_step(step_res, pkt.received_ms);
            }
        }

        if (!traffic_enabled) return;

        const std::uint64_t      sock_sess = iot_socket ? iot_socket->session() : 0;
        const ElevatorStepResult poll_res =
            elevator_state->poll(step_ts, sock_conn, sock_sess, overflowed);
        if (poll_res.gap_triggered || !poll_res.primary_events.empty() ||
            !poll_res.secondary_events.empty()) {
            process_elevator_step(poll_res, step_ts);
        } else {
            const CallStepResult cres =
                call_tracker->poll(elevator_state->primary_timeline().recent_stops(),
                                   elevator_state->secondary_timeline().recent_stops(), step_ts);
            trip_assembler->on_auto_call_confirmations(cres.auto_confirmations);
            trip_assembler->on_completed_calls(cres.completed_car_calls, cres.completed_hall_calls,
                                               step_ts);
            traffic_writer->enqueue_calls(cres);
        }

        floor_decision_inbox.drain(drained_floor_decisions);
        for (const auto& fd : drained_floor_decisions) {
            if (fd.decision.state == FloorCallState::Sent) {
                call_tracker->on_auto_call_sent(fd.decision.request_id, fd.decision.floor,
                                                fd.timestamp_ms);
            }
            trip_assembler->on_floor_call_decision(fd.decision, fd.timestamp_ms);
        }
    };

    auto poll_and_publish_traffic = [&](double step_ts) {
        if (!traffic_enabled) return;
        floor_decision_inbox.drain(drained_floor_decisions);
        for (const auto& fd : drained_floor_decisions) {
            if (fd.decision.state == FloorCallState::Sent) {
                call_tracker->on_auto_call_sent(fd.decision.request_id, fd.decision.floor,
                                                fd.timestamp_ms);
            }
            trip_assembler->on_floor_call_decision(fd.decision, fd.timestamp_ms);
        }
        const TripAssemblerOutput pout = trip_assembler->poll(step_ts);
        traffic_writer->enqueue_assembler_output(pout);

        SystemTrafficSnapshot ts;
        ts.enabled            = true;
        ts.queue_size         = traffic_writer->queue_size();
        ts.dropped            = traffic_writer->dropped_count();
        ts.open_trips         = trip_assembler->open_trip_count();
        ts.open_calls         = call_tracker->open_call_count();
        const double last_msg = elevator_state->last_any_message_ms();
        ts.register_age_ms =
            last_msg >= 0.0
                ? static_cast<std::int64_t>(std::llround(std::max(0.0, step_ts - last_msg)))
                : -1;
        ts.register_invalid =
            elevator_state->register_invalid_count() + call_tracker->invalid_mask_bits_count();
        ts.run_counter_mismatch = elevator_state->run_counter_mismatch_count();
        ts.visitors_active      = traffic_writer->visitors_active();
        ts.write_errors         = traffic_writer->write_error_count();
        system_metrics.set_traffic(ts);
    };

    while (true) {
        double     t0               = now_ms();
        double     wait_ms          = -1.0;
        const auto include_deadline = [&](double deadline_ms) {
            const double remaining_ms = std::max(0.0, deadline_ms - now_ms());
            wait_ms = wait_ms < 0.0 ? remaining_ms : std::min(wait_ms, remaining_ms);
        };
        if (use_resident_db && catalog_reloader.enabled()) {
            include_deadline(catalog_reloader.next_deadline_ms());
        }
        if (occupancy_counter) include_deadline(next_occupancy_update_ms);
        // Fall-only runs (no resident DB, no occupancy) would otherwise wait for a frame forever
        // during a camera outage and the stop clock / end timers would stand still.
        if (fall_detector) include_deadline(next_fall_tick_ms);
        FrameWaitResult wait_result =
            wait_for_frame_or_deadline(&slot, &g_stop, &last_seq, &frame, wait_ms);
        if (wait_result == FrameWaitResult::Stop) break;
        const bool have_frame = (wait_result == FrameWaitResult::Frame);

        // Poll at a frame-boundary safe point. The timed capture wait above
        // reaches this block even during an RTSP outage (no frame available).
        double reload_overhead_ms = 0.0;
        if (use_resident_db && catalog_reloader.enabled() &&
            now_ms() >= catalog_reloader.next_deadline_ms()) {
            const double             reload_start = now_ms();
            ResidentCatalogCandidate candidate;
            std::string              reload_error;
            auto reload_result = catalog_reloader.poll(now_ms(), candidate, reload_error);
            if (reload_result == ResidentCatalogReloader::PollResult::Reloaded) {
                const size_t resident_count  = candidate.fingerprint.resident_count;
                const size_t embedding_count = candidate.fingerprint.embedding_count;
                match_engine                 = std::move(candidate.matcher);
                resident_by_id               = std::move(candidate.resident_by_id);
                CatalogReconcileResult reconciled =
                    reconcile_catalog_runtime(candidate.diff, tracker.get(), interaction);
                for (int id : reconciled.affected_subject_keys) {
                    confirmed_track_ids.erase(id);
                    recog_acc.reset_track(id);
                }
                catalog_reloader.accept(candidate);
                const auto format_catalog_ids = [&](const std::set<int64_t>& ids) {
                    std::string formatted;
                    for (const int64_t id : ids) {
                        if (!formatted.empty()) formatted += ',';
                        const auto resident_it = candidate.resident_by_id.find(id);
                        if (resident_it != candidate.resident_by_id.end() &&
                            !resident_it->second.ext_id.empty()) {
                            formatted += resident_it->second.ext_id;
                        } else {
                            formatted += std::to_string(id);
                        }
                    }
                    return formatted.empty() ? std::string("-") : formatted;
                };
                LOG_INFO("db-reload",
                         "generation=%llu residents=%zu embeddings=%zu "
                         "latency_ms=%.2f added=%s changed=%s removed=%s "
                         "affected_subjects=%zu live_tracks=%d",
                         (unsigned long long)catalog_reloader.generation(), resident_count,
                         embedding_count, now_ms() - reload_start,
                         format_catalog_ids(candidate.diff.added).c_str(),
                         format_catalog_ids(candidate.diff.changed).c_str(),
                         format_catalog_ids(candidate.diff.removed).c_str(),
                         reconciled.affected_subject_keys.size(),
                         reconciled.invalidated_live_tracks);
                if (match_engine.empty())
                    LOG_WARN("db-reload", "catalog has no embeddings; everyone will be unknown");
            } else if (reload_result == ResidentCatalogReloader::PollResult::Failed) {
                const double n = now_ms();
                if (n - last_reload_error_log_ms >= 5000.0) {
                    LOG_WARN("db-reload", "reload failed error=%s; keeping generation=%llu",
                             reload_error.empty() ? "unknown" : reload_error.c_str(),
                             (unsigned long long)catalog_reloader.generation());
                    last_reload_error_log_ms = n;
                }
            }
            reload_overhead_ms = now_ms() - reload_start;
        }

        drain_traffic_inputs(now_ms());

        // SOS events (SOS-1 pet-alone + SOS-2 fall): the delivery side (IoT Core) is out of scope
        // for W6. Drain the shared bounded queue once per loop so nothing sits in it unseen, and
        // log the queue counters once a minute when they change (a slow consumer shows as dropped).
        {
            std::vector<SosEvent> handed_over;
            if (sos_events.drain(handed_over) > 0) {
                for (const SosEvent& event : handed_over) {
                    const char* tag = (event.type == SosEventType::Fall) ? "fall" : "sos1";
                    LOG_DEBUG(tag, "event type=%d phase=%d cabin=%d ts_ms=%.0f",
                              static_cast<int>(event.type), static_cast<int>(event.phase),
                              event.cabin_id, event.ts_ms);
                }
            }
        }
        if ((pet_alone_rule || fall_detector) && now_ms() >= next_sos_queue_log_ms) {
            next_sos_queue_log_ms                = now_ms() + 60000.0;
            const SosEventQueueStats queue_stats = sos_events.stats();
            if (queue_stats.pushed != last_sos_pushed) {
                last_sos_pushed = queue_stats.pushed;
                LOG_INFO("sos", "event queue pushed=%llu delivered=%llu dropped=%llu pending=%zu",
                         (unsigned long long)queue_stats.pushed,
                         (unsigned long long)queue_stats.popped,
                         (unsigned long long)queue_stats.dropped, queue_stats.size);
            }
        }
        if (fall_detector && now_ms() >= next_fall_stats_log_ms) {
            next_fall_stats_log_ms = now_ms() + 60000.0;
            const FallStats& fs    = fall_detector->stats();
            LOG_INFO("fall",
                     "stats trips=%llu discarded=%llu alerts=%llu ends=%llu "
                     "post_trip_standing=%llu not_visible=%llu ambiguous=%llu handoffs=%llu "
                     "signal_lost=%llu",
                     (unsigned long long)fs.trips, (unsigned long long)fs.trips_discarded,
                     (unsigned long long)fs.alerts, (unsigned long long)fs.ends,
                     (unsigned long long)fs.post_trip_standing, (unsigned long long)fs.not_visible,
                     (unsigned long long)fs.ambiguous, (unsigned long long)fs.handoffs,
                     (unsigned long long)fs.signal_lost);
        }

        // Why the count is Uncertain: cumulative reason counts, once a minute
        // and only when something changed.
        if (occupancy_counter && now_ms() >= next_reason_log_ms) {
            next_reason_log_ms = now_ms() + 60000.0;
            std::uint64_t total = 0;
            std::string   summary;
            for (const auto& entry : occupancy_counter->uncertain_reason_counts()) {
                total += entry.second;
                std::string key = entry.first;
                std::replace(key.begin(), key.end(), ' ', '_');
                if (!summary.empty()) summary += ',';
                summary += key + "=" + std::to_string(entry.second);
            }
            if (total != last_reason_total) {
                last_reason_total = total;
                LOG_INFO("occupancy", "uncertain_reasons %s", summary.c_str());
            }
        }

        if (!have_frame || frame.empty()) {
            const double no_frame_now = now_ms();
            // Timed wakeups (catalog_reloader, fall_detector, occupancy timer) can return
            // Timeout between normal 25 fps camera frames. Only treat as a real RTSP outage
            // once the gap since the last decoded frame actually reaches empty_max_gap_ms.
            const double outage_gap_ms =
                occupancy_guard ? sos1_cfg.occupancy.empty_max_gap_ms : 1500.0;
            const bool real_outage =
                (last_valid_frame_ms < 0.0) ||
                (no_frame_now - last_valid_frame_ms >= outage_gap_ms);
            run_fall_tick(nullptr, 0, 0, no_frame_now);
            if (occupancy_counter) {
                if (real_outage) {
                    occ_update = occupancy_counter->update({}, 0, 0, no_frame_now, false, false);
                    system_metrics.set_occupancy(occ_update.count,
                                                 occ_update.confidence ==
                                                     OccupancyConfidence::Uncertain);
                    publish_occupancy_diag();
                    if (occupancy_guard) occupancy_guard->on_no_frame(no_frame_now);
                    if (pet_alone_rule) {
                        PetObservation outage;
                        outage.ts_ms       = no_frame_now;
                        outage.frame_valid = false;
                        pet_alone_rule->update(outage);
                    }
                    if (traffic_enabled) {
                        traffic_writer->enqueue_assembler_output(
                            trip_assembler->on_occupancy(occ_update, no_frame_now));
                    }
                }
                next_occupancy_update_ms = no_frame_now + 1000.0;
            }
            poll_and_publish_traffic(no_frame_now);
            continue;
        }
        // Keep stage timing semantically stable: polling affects wall-clock FPS
        // but is not capture or per-frame inference work.
        t0 += reload_overhead_ms;
        double t1           = now_ms();
        last_valid_frame_ms = t1;

        // Log the first decoded frame; compute UI scale only when preview is enabled.
        if (!first_frame_ready) {
            if (cfg.preview) {
                ui = UiScale::compute(frame.rows, cfg.ui_scale_override);
                LOG_INFO("ui",
                         "frame=%dx%d ui_scale=%.2f%s (font=%.2f/%.2f, "
                         "line=%d/%d, hud_h=%d)",
                         frame.cols, frame.rows, ui.scale,
                         cfg.ui_scale_override > 0 ? " (manual)" : " (auto)", ui.font_label,
                         ui.font_hud, ui.line_thick, ui.line_thin, ui.hud_h);
            } else {
                LOG_INFO("cam", "first frame=%dx%d", frame.cols, frame.rows);
            }
            first_frame_ready = true;
        }

        FrameContext tracker_frame{frame_id, now_ms(), frame.cols, frame.rows};
        if (adaptive && tracker) {
            std::set<int> live_ids;
            for (const auto& track : tracker->active_tracks())
                live_ids.insert(track.id);
            for (auto it = confirmed_track_ids.begin(); it != confirmed_track_ids.end();) {
                if (!live_ids.count(*it))
                    it = confirmed_track_ids.erase(it);
                else
                    ++it;
            }
        }

        bool run_person = use_tracker && (frame_id % cfg.person_every == 0);
        bool run_face   = true;
        if (adaptive) {
            const double seen_ms = door_received_ms.load();
            const bool   fresh   = iot_socket && iot_socket->connected() &&
                               door_session.load() == iot_socket->session() && seen_ms >= 0.0;
            const DoorSignal signal = decode_door_register(door_register.load(), fresh);
            const auto before = summarize_door_tracks(tracker->active_tracks(), confirmed_track_ids,
                                                      use_resident_db);
            if (occupancy_counter) {
                const bool need_idle_yolo =
                    (pet_alone_rule != nullptr) || occupancy_counter->needs_reconcile() ||
                    (traffic_enabled && trip_assembler->open_trip_count() > 0);
                door_scheduler.set_idle_person_interval_ms(
                    need_idle_yolo ? sos1_cfg.occupancy.idle_person_interval_ms : 0.0);
            }
            const DoorRunPlan plan =
                door_scheduler.plan(tracker_frame.timestamp_ms, signal, before);
            run_person = plan.run_person;
            run_face   = plan.run_face;
            if (!door_state_logged || plan.state != previous_door_state) {
                LOG_INFO("scheduler", "state=%s door_fresh=%d tracks=%d unresolved=%d",
                         door_inference_state_name(plan.state), signal.fresh ? 1 : 0, before.active,
                         before.unresolved);
                previous_door_state = plan.state;
                door_state_logged   = true;
            }
        }

        // ---- Preprocess (letterbox 640x640, shared for YOLO + SCRFD) ----
        PreInfo pre;
        if (run_person || run_face)
            detect_preprocess(frame, npu_input.data(), NPU_INPUT_W, NPU_INPUT_H, pre);
        double t2 = now_ms();

        // ---- YOLO person detect (optional, skipped some frames) ----
        double t_yolo = 0.0;
        persons.clear();
        if (run_person) {
            if (tracker) tracker->predict(tracker_frame);
            void*  ins[] = {npu_input.data()};
            double y0    = now_ms();
            awnn_set_input_buffers(yolo_ctx, ins);
            awnn_run(yolo_ctx);
            ++yolo_runs;
            float** youts = awnn_get_output_buffers(yolo_ctx);
            yolo.decode(youts, pre, cfg.person_decode_threshold(), /*nms=*/0.45f, persons);
            // Cat/dog alert from the SAME YOLO outputs (no extra NPU run).
            // Animals are NOT fed to the person tracker / SCRFD / recog.
            yolo.decode_animals(youts, pre, cfg.animal_thr, /*nms=*/0.45f, animals);
            t_yolo = now_ms() - y0;
            tracker->update(persons, tracker_frame);

            if (!animals.empty()) {
                int   cat_n = 0, dog_n = 0;
                float cat_best = 0.0f, dog_best = 0.0f;
                for (const auto& d : animals) {
                    if (d.class_id == YoloDecoder::kCocoCat) {
                        ++cat_n;
                        cat_best = std::max(cat_best, d.score);
                    } else if (d.class_id == YoloDecoder::kCocoDog) {
                        ++dog_n;
                        dog_best = std::max(dog_best, d.score);
                    }
                }
                const double tnow          = tracker_frame.timestamp_ms;
                bool         save_snapshot = false;
                std::string  snap_species;
                float        snap_score = 0.0f;
                if (dog_n > 0 && tnow - last_dog_alert_ms >= kAnimalAlertCooldownMs) {
                    LOG_WARN("animal", "detected species=%s count=%d score=%.2f",
                             coco_animal_name(YoloDecoder::kCocoDog), dog_n, dog_best);
                    last_dog_alert_ms = tnow;
                    save_snapshot     = true;
                    snap_species      = coco_animal_name(YoloDecoder::kCocoDog);
                    snap_score        = dog_best;
                }
                if (cat_n > 0 && tnow - last_cat_alert_ms >= kAnimalAlertCooldownMs) {
                    LOG_WARN("animal", "detected species=%s count=%d score=%.2f",
                             coco_animal_name(YoloDecoder::kCocoCat), cat_n, cat_best);
                    last_cat_alert_ms = tnow;
                    if (!save_snapshot) {
                        snap_species = coco_animal_name(YoloDecoder::kCocoCat);
                        snap_score   = cat_best;
                    } else {
                        snap_species = "cat_dog";
                        snap_score   = std::max(snap_score, cat_best);
                    }
                    save_snapshot = true;
                }
                if (save_snapshot) {
                    if (frame_has_people()) {
                        ++snapshots_skipped_people;
                        LOG_INFO("animal", "snapshot not taken: people in frame (skipped=%llu)",
                                 (unsigned long long)snapshots_skipped_people);
                    } else {
                        animal_writer.enqueue(frame, animals, cfg.cabin_id, snap_species,
                                              snap_score);
                    }
                }
            }
        }
        // On skipped frames, tracker still ages — advance with empty detections?
        // No: we shouldn't kill tracks just because we skipped YOLO. Skip update.
        double t3 = now_ms();

        // Capture thread supplies every raw camera frame to the recorder.
        // Inference only updates the stable presence trigger.
        event_recorder.set_person_present(tracker && tracker->tracked_count() > 0,
                                          tracker_frame.timestamp_ms);

        if (adaptive && !run_face) {
            const auto after = summarize_door_tracks(tracker->active_tracks(), confirmed_track_ids,
                                                     use_resident_db);
            run_face         = door_scheduler.face_after_person(tracker_frame.timestamp_ms, after);
        }

        // ---- SCRFD face detect ----
        faces.clear();
        if (run_face) {
            void* det_inputs[] = {npu_input.data()};
            awnn_set_input_buffers(det_ctx, det_inputs);
            awnn_run(det_ctx);
            ++face_runs;
            float** dets_out = awnn_get_output_buffers(det_ctx);
            scrfd.decode(dets_out, pre, /*score=*/0.5f, /*nms=*/0.4f, faces);
        }
        double t4 = now_ms();

        std::vector<TrackView> track_views;
        std::vector<int>       face_track_ids(faces.size(), -1);
        if (tracker) {
            track_views    = tracker->active_tracks();
            face_track_ids = associate_faces_to_tracks(faces, track_views);
        }

        // ---- SOS-2 fall detection (pure, synchronous). Every iteration, so the trip and
        // stop clocks keep running; track boxes only when YOLO ran. ----
        run_fall_tick(run_person ? &track_views : nullptr, frame.cols, frame.rows,
                      tracker_frame.timestamp_ms);

        // ---- Occupancy counting ----
        occ_update.events.clear();
        if (occupancy_counter && tracker) {
            if (run_person) {
                const bool tracking_unreliable =
                    adaptive && previous_door_state == DoorInferenceState::Degraded;
                occ_update = occupancy_counter->update(track_views, frame.cols, frame.rows,
                                                       tracker_frame.timestamp_ms, true,
                                                       tracking_unreliable);

                // Person evidence of this YOLO run, shared by the guard and SOS-1.
                int confirmed_tracks = 0;
                for (const TrackView& view : track_views) {
                    if (view.state == ByteTrackState::Tracked ||
                        view.state == ByteTrackState::Lost) {
                        ++confirmed_tracks;
                    }
                }
                int person_dets = 0;
                for (const PersonDet& det : persons) {
                    if (det.score >= cfg.person_thr) ++person_dets;
                }

                // OCC-R8: visually empty long enough => reset a drifting count.
                if (occupancy_guard) {
                    PersonObservation person_obs;
                    person_obs.ts_ms            = tracker_frame.timestamp_ms;
                    person_obs.confirmed_tracks = confirmed_tracks;
                    person_obs.person_dets      = person_dets;
                    person_obs.door = guard_door_state(adaptive, previous_door_state);
                    person_obs.frame_valid      = true;
                    if (occupancy_guard->on_yolo_run(*occupancy_counter, person_obs)) {
                        occ_update.count      = occupancy_counter->count();
                        occ_update.confidence = occupancy_counter->confidence();
                    }
                }

                // SOS-1: pet alone in the cabin (animal boxes come from the same YOLO run).
                if (pet_alone_rule) {
                    PetObservation pet_obs;
                    pet_obs.ts_ms           = tracker_frame.timestamp_ms;
                    pet_obs.frame_valid     = true;
                    pet_obs.persons_visible = confirmed_tracks;
                    pet_obs.person_dets     = person_dets;
                    pet_obs.count           = occupancy_counter->count();
                    pet_obs.count_certain =
                        occupancy_counter->confidence() == OccupancyConfidence::Certain;
                    pet_obs.drift_suspect = occupancy_counter->drift_suspect();
                    std::vector<AnimalDet> cabin_animals; // only these may be shown in a snapshot
                    for (const AnimalDet& animal : animals) {
                        const BoxF box{animal.x1, animal.y1, animal.x2, animal.y2};
                        if (!occupancy_counter->box_foot_in_cabin(box, frame.cols, frame.rows)) {
                            continue;
                        }
                        cabin_animals.push_back(animal);
                        if (animal.class_id == YoloDecoder::kCocoDog) ++pet_obs.dogs_in_cabin;
                        if (animal.class_id == YoloDecoder::kCocoCat) ++pet_obs.cats_in_cabin;
                        pet_obs.best_score = std::max(pet_obs.best_score, animal.score);
                    }
                    for (SosEvent& event : pet_alone_rule->update(pet_obs)) {
                        if (event.phase == SosEventPhase::Start) {
                            // The rule already needs nobody confirmed; the snapshot additionally
                            // needs nothing person-like at all in this frame.
                            if (frame_has_people()) {
                                ++snapshots_skipped_people;
                                LOG_INFO("animal",
                                         "pet-alone snapshot not taken: people in frame "
                                         "(skipped=%llu)",
                                         (unsigned long long)snapshots_skipped_people);
                            } else {
                                animal_writer.enqueue(frame, cabin_animals, cfg.cabin_id,
                                                      event.species, pet_obs.best_score);
                            }
                        }
                        sos_events.push(std::move(event));
                    }
                }

                system_metrics.set_occupancy(occ_update.count, occ_update.confidence ==
                                                                   OccupancyConfidence::Uncertain);
                publish_occupancy_diag();
                for (const auto& ev : occ_update.events) {
                    // SOS-2: a person who leaves through the door is not lying in the cabin.
                    if (fall_detector && ev.direction == OccupancyEventDirection::Exit) {
                        for (SosEvent& event :
                             fall_detector->on_track_exit(ev.track_id, tracker_frame.timestamp_ms)) {
                            sos_events.push(std::move(event));
                        }
                    }
                    LOG_INFO("occupancy", "%s track=%d count=%d confidence=%s",
                             ev.direction == OccupancyEventDirection::Entry ? "ENTRY" : "EXIT",
                             ev.track_id, occ_update.count,
                             occ_update.confidence == OccupancyConfidence::Certain ? "certain"
                                                                                   : "uncertain");
                }
                if (traffic_enabled) {
                    traffic_writer->enqueue_assembler_output(
                        trip_assembler->on_occupancy(occ_update, tracker_frame.timestamp_ms));

                    std::vector<int> alive_tids;
                    alive_tids.reserve(track_views.size());
                    for (const TrackView& view : track_views) {
                        if (view.state == ByteTrackState::Tracked ||
                            view.state == ByteTrackState::Lost) {
                            alive_tids.push_back(view.id);
                        }
                    }
                    const bool cabin_empty_now =
                        (confirmed_tracks == 0 && person_dets == 0 &&
                         (!adaptive ||
                          previous_door_state == DoorInferenceState::Idle ||
                          previous_door_state == DoorInferenceState::EmptyGrace));
                    traffic_writer->enqueue_assembler_output(trip_assembler->on_cabin_tracks(
                        alive_tids, cabin_empty_now, tracker_frame.timestamp_ms));
                }
            }
            next_occupancy_update_ms = tracker_frame.timestamp_ms + 1000.0;
        }

        // ---- Face → Track association + recognition scheduling ----
        // For each face:
        //   - if tracker on: find enclosing person track; else use face bbox directly
        //   - if track needs_recog (or no tracker): run recog, record result
        std::vector<FaceLabel> face_labels(faces.size());

        // Collect (subject_key, MatchResult) for the interaction state machine.
        // subject_key = track_id when the tracker is on; otherwise we use a
        // single stable key (0) assigned to the largest face in the frame.
        std::vector<std::pair<int, MatchResult>> subjects;
        int                                      best_face_idx  = -1;
        float                                    best_face_area = -1.0f;

        double t_recog_total = 0.0;
        if (recog_enabled && recognizer) {
            double r0 = now_ms();
            for (size_t f = 0; f < faces.size(); ++f) {
                const auto& fd = faces[f];
                float area     = std::max(0.0f, (fd.x2 - fd.x1)) * std::max(0.0f, (fd.y2 - fd.y1));
                face_labels[f].area = area;
                if (area > best_face_area) {
                    best_face_area = area;
                    best_face_idx  = (int)f;
                }

                std::optional<TrackView> linked_track;
                bool                     need_recog = true;
                if (use_tracker) {
                    if (face_track_ids[f] >= 0)
                        linked_track = tracker->find_track(face_track_ids[f]);
                    if (linked_track) {
                        face_labels[f].track_id = linked_track->id;
                        need_recog              = tracker->needs_recognition(linked_track->id,
                                                                             tracker_frame.timestamp_ms);
                        // The Track snapshot remains authoritative even when
                        // SCRFD temporarily misses a face in later frames.
                        face_labels[f].resident_id = linked_track->identity.resident_id;
                        face_labels[f].name        = linked_track->identity.resident_id >= 0
                                                         ? linked_track->identity.display_name
                                                         : "unknown";
                        face_labels[f].sim         = linked_track->identity.similarity;
                        face_labels[f].stat = need_recog ? 'r' : 'c'; // r=recog now, c=cached
                    } else {
                        // Face detected but no person track around it — recog anyway
                        // (person detection may have missed this person for a frame)
                        face_labels[f].stat = 'o'; // orphan
                    }
                }

                if (adaptive && !linked_track) continue;

                // Opportunistic early re-sample for unknown tracks when a much sharper,
                // frontal face appears (minimum 300 ms spacing so blurry frames cost zero NPU).
                FaceQualityResult fq;
                bool              fq_evaluated      = false;
                bool              self_enroll_probe = false;
                if (!need_recog && use_resident_db && linked_track &&
                    linked_track->identity.resident_id < 0 &&
                    recog_acc.wants_fast_retry(linked_track->id, tracker_frame.timestamp_ms)) {
                    need_recog          = true;
                    face_labels[f].stat = 'r';
                } else if (!need_recog && traffic_enabled && use_resident_db && linked_track &&
                           linked_track->identity.resident_id < 0 &&
                           (linked_track->identity.last_recognition_attempt_ms < 0.0 ||
                            tracker_frame.timestamp_ms -
                                    linked_track->identity.last_recognition_attempt_ms >=
                                300.0)) {
                    fq           = evaluate_face_quality(frame, fd);
                    fq_evaluated = true;
                    const float best_q =
                        trip_assembler->best_sample_quality_for_track(linked_track->id);
                    if (fq.accepted && (best_q < 0.25f || fq.quality > best_q + 0.08f)) {
                        need_recog          = true;
                        face_labels[f].stat = 'r';
                    }
                } else if (!need_recog && use_resident_db && linked_track &&
                           linked_track->identity.latched &&
                           linked_track->identity.resident_id >= 0) {
                    const bool can_self_enroll = self_enroller.can_probe_track(
                        linked_track->id, linked_track->identity.resident_id,
                        tracker_frame.timestamp_ms);
                    bool can_resident_sample = false;
                    if (traffic_enabled && cfg.traffic_save_faces == TrafficSaveFaces::All) {
                        const auto pit = resident_sample_probe_ms.find(linked_track->id);
                        can_resident_sample =
                            (pit == resident_sample_probe_ms.end()) ||
                            (tracker_frame.timestamp_ms - pit->second >= 400.0);
                    }
                    if (can_self_enroll || can_resident_sample) {
                        fq           = evaluate_face_quality(frame, fd);
                        fq_evaluated = true;
                        const bool trigger_self_enroll =
                            can_self_enroll && fq.accepted &&
                            fq.quality >= self_enroller.config().min_quality;
                        bool trigger_resident_sample = false;
                        if (can_resident_sample && fq.accepted) {
                            const float best_q =
                                trip_assembler->best_sample_quality_for_track(linked_track->id);
                            trigger_resident_sample =
                                (best_q < 0.25f || fq.quality > best_q + 0.08f);
                        }
                        if (trigger_self_enroll || trigger_resident_sample) {
                            self_enroll_probe = true;
                            need_recog        = true;
                            if (trigger_self_enroll) {
                                self_enroller.mark_track_probed(linked_track->id,
                                                                tracker_frame.timestamp_ms);
                            }
                            if (trigger_resident_sample) {
                                resident_sample_probe_ms[linked_track->id] =
                                    tracker_frame.timestamp_ms;
                                if (resident_sample_probe_ms.size() > 128) {
                                    auto oldest = resident_sample_probe_ms.begin();
                                    for (auto it = resident_sample_probe_ms.begin();
                                         it != resident_sample_probe_ms.end(); ++it) {
                                        if (it->second < oldest->second) oldest = it;
                                    }
                                    resident_sample_probe_ms.erase(oldest);
                                }
                            }
                        }
                    }
                }

                if (!need_recog) continue;

                align_face_112(frame, fd.landmarks, aligned);
                if (aligned.empty()) {
                    if (!self_enroll_probe) face_labels[f].stat = 'A';
                    continue;
                }
                ++recog_runs;
                if (!recognizer->extract(aligned, emb)) {
                    if (!self_enroll_probe) face_labels[f].stat = 'E';
                    continue;
                }

                auto maybe_self_enroll = [&](int64_t target_rid) {
                    if (!use_resident_db || target_rid < 0 || match_engine.vector_count() == 0) {
                        return;
                    }
                    if (!self_enroller.can_probe_resident(target_rid, tracker_frame.timestamp_ms)) {
                        return;
                    }
                    if (!fq_evaluated) {
                        fq           = evaluate_face_quality(frame, fd);
                        fq_evaluated = true;
                    }
                    if (!fq.accepted || fq.quality < self_enroller.config().min_quality) {
                        return;
                    }
                    const SelfEnrollMatchStats st = match_engine.evaluate_for_self_enroll(emb);
                    if (!self_enroller.try_accept(target_rid, st, fq.quality,
                                                  tracker_frame.timestamp_ms)) {
                        return;
                    }
                    CabinEmbeddingRequest req;
                    req.resident_id            = target_rid;
                    req.cabin_id               = cfg.cabin_id;
                    req.quality_score          = fq.quality;
                    req.max_cabin_embeddings   = self_enroller.config().max_cabin_embeddings;
                    req.replace_quality_margin = self_enroller.config().replace_quality_margin;
                    req.vector                 = emb;
                    req.cabin_faces_dir        = resident_cabin_faces_dir;
                    cv::Mat          portrait   = extract_portrait_crop(frame, fd, 512, 2.0f);
                    const cv::Mat&   src_crop   = portrait.empty() ? aligned : portrait;
                    std::vector<int> png_params = {cv::IMWRITE_PNG_COMPRESSION, 3};
                    cv::imencode(".png", src_crop, req.jpeg_bytes, png_params);
                    resident_db.enqueue_cabin_embedding(std::move(req));
                };

                auto record_traffic_face_sample = [&](int64_t matched_rid, int64_t best_cand_rid,
                                                      float best_cand_sim) {
                    if (!linked_track || !traffic_enabled || !use_resident_db) return;
                    if (matched_rid >= 0 && cfg.traffic_save_faces != TrafficSaveFaces::All) return;
                    if (!fq_evaluated) {
                        fq           = evaluate_face_quality(frame, fd);
                        fq_evaluated = true;
                    }
                    // Tier-1 (fq.accepted): sharp, frontal face >= 70px (quality in [0.25, 1.0]).
                    // Tier-2 fallback: always guarantee 1 photo for recognized residents, and for
                    // unknown faces with an extracted embedding above a light floor
                    // (det >= 0.55 and face >= 50px). Tier-1 crops always override fallback crops.
                    const bool is_recognized = (matched_rid >= 0);
                    const bool allow_fallback =
                        is_recognized || (fd.score >= 0.55f && fq.min_dim_px >= 50.0f);
                    if (!fq.accepted && !allow_fallback) return;

                    FaceSample fs;
                    fs.embedding      = emb;
                    fs.tier1_accepted = fq.accepted;
                    if (fq.accepted) {
                        fs.quality = fq.quality;
                    } else {
                        const float det_part =
                            std::max(0.0f, std::min(1.0f, (fd.score - 0.30f) / 0.65f));
                        const float size_part =
                            std::max(0.0f, std::min(1.0f, fq.min_dim_px / 180.0f));
                        fs.quality = 0.02f + 0.18f * (0.60f * det_part + 0.40f * size_part);
                    }
                    fs.det_score = fd.score;
                    fs.sharpness = fq.sharpness > 0.0f ? fq.sharpness : -1.0f;
                    fs.face_px   = static_cast<int>(std::lround(fq.min_dim_px));
                    if (matched_rid < 0) {
                        fs.best_resident_id  = best_cand_rid;
                        fs.best_resident_sim = best_cand_sim;
                    }
                    if (trip_assembler->wants_crop_for_track(linked_track->id, fs.quality)) {
                        cv::Mat        portrait = extract_portrait_crop(frame, fd, 512, 2.0f);
                        const cv::Mat& src_crop = portrait.empty() ? aligned : portrait;
                        fs.crop_w               = src_crop.cols;
                        fs.crop_h               = src_crop.rows;
                        const std::size_t bytes = src_crop.total() * src_crop.elemSize();
                        if (src_crop.isContinuous()) {
                            fs.crop_bgr_112.assign(src_crop.data, src_crop.data + bytes);
                        } else {
                            cv::Mat cont = src_crop.clone();
                            fs.crop_bgr_112.assign(cont.data, cont.data + bytes);
                        }
                    }
                    trip_assembler->on_face_sample(linked_track->id, std::move(fs),
                                                   tracker_frame.timestamp_ms);
                };

                if (self_enroll_probe) {
                    const int64_t latched_rid = linked_track->identity.resident_id;
                    maybe_self_enroll(latched_rid);
                    record_traffic_face_sample(latched_rid, -1, -1.0f);
                    continue;
                }

                // ---- Matching: resident-db (MatchEngine) or legacy (.fdb) ----
                std::string name;
                char        stat;
                float       sim      = 0.0f;
                int64_t     rid      = -1;
                int64_t     best_rid = -1;
                float       best_sim = -1.0f;
                if (use_resident_db) {
                    if (match_engine.vector_count() == 0) {
                        face_labels[f].stat = 'D';
                        continue;
                    }
                    if (!fq_evaluated) {
                        fq           = evaluate_face_quality(frame, fd);
                        fq_evaluated = true;
                    }
                    int                fused_n = 1;
                    std::vector<float> fused_emb;
                    const std::vector<float>* query_ptr = &emb;
                    if (linked_track) {
                        fused_emb = recog_acc.add_and_fuse(linked_track->id, emb, fq.quality,
                                                           fq.accepted, tracker_frame.timestamp_ms,
                                                           fused_n);
                        if (!fused_emb.empty()) query_ptr = &fused_emb;
                    }
                    const MatchTop2 top2 = match_engine.match_top2(*query_ptr, -1.0f);
                    best_rid             = top2.best.resident_id;
                    best_sim             = top2.best.similarity;
                    sim                  = best_sim;
                    bool is_tentative    = false;
                    if (linked_track) {
                        const TrackMatchDecision dec = recog_acc.evaluate_and_record(
                            linked_track->id, top2, eff.match_thr, fused_n,
                            tracker_frame.timestamp_ms);
                        rid          = dec.should_latch ? dec.resident_id : -1;
                        is_tentative = dec.tentative;
                        if (dec.margin_rejected && Logger::instance().enabled(LogLevel::DEBUG)) {
                            LOG_DEBUG("recog",
                                      "margin_reject tid=%d best_rid=%lld sim=%.3f second=%.3f "
                                      "margin=%.3f fused=%d",
                                      linked_track->id, (long long)best_rid, best_sim,
                                      dec.runner_up_sim, dec.margin, fused_n);
                        } else if (dec.tentative && Logger::instance().enabled(LogLevel::DEBUG)) {
                            LOG_DEBUG("recog",
                                      "tentative tid=%d rid=%lld sim=%.3f hits=%d/%d fused=%d",
                                      linked_track->id, (long long)dec.resident_id, dec.similarity,
                                      dec.confirm_hits, recog_acc.config().min_confirm_hits,
                                      fused_n);
                        }
                    } else {
                        const float margin = (top2.runner_up.resident_id >= 0)
                                                 ? (best_sim - top2.runner_up.similarity)
                                                 : 1.0f;
                        const bool  margin_ok =
                            (top2.runner_up.resident_id < 0) ||
                            (recog_acc.config().match_margin <= 0.0f) ||
                            (margin >= recog_acc.config().match_margin) ||
                            (best_sim >= eff.match_thr + recog_acc.config().margin_bypass_bonus);
                        rid = (best_rid >= 0 && best_sim >= eff.match_thr && margin_ok) ? best_rid
                                                                                        : -1;
                    }
                    if (rid >= 0) {
                        auto it = resident_by_id.find(rid);
                        // Prefer greeting_name for the overlay; fall back to name.
                        if (it != resident_by_id.end() && !it->second.greeting_name.empty()) {
                            name = it->second.greeting_name;
                        } else if (it != resident_by_id.end()) {
                            name = it->second.name;
                        } else {
                            name = "id:" + std::to_string(rid);
                        }
                        stat = 'M';
                    } else {
                        name = "unknown";
                        stat = is_tentative ? 't' : 'U';
                    }
                } else {
                    if (face_db.size() == 0) {
                        face_labels[f].stat = 'D';
                        continue;
                    }
                    int idx = face_db.match(emb, cfg.match_threshold, sim);
                    if (idx >= 0) {
                        name = face_db.all()[idx].name;
                        rid  = idx;
                        stat = 'M';
                    } else {
                        name = "unknown";
                        stat = 'U';
                    }
                }

                face_labels[f].name        = name;
                face_labels[f].sim         = sim;
                face_labels[f].stat        = stat;
                face_labels[f].resident_id = rid;

                if (linked_track) {
                    face_labels[f].track_id = linked_track->id;
                    tracker->record_recognition(linked_track->id, rid, name, sim,
                                                tracker_frame.timestamp_ms);
                    if (auto refreshed = tracker->find_track(linked_track->id)) {
                        face_labels[f].resident_id = refreshed->identity.resident_id;
                        face_labels[f].name        = refreshed->identity.resident_id >= 0
                                                         ? refreshed->identity.display_name
                                                         : "unknown";
                        face_labels[f].sim         = refreshed->identity.similarity;
                        if (refreshed->identity.latched && rid >= 0 &&
                            refreshed->identity.resident_id == rid) {
                            maybe_self_enroll(rid);
                        }
                    }
                    record_traffic_face_sample(rid, best_rid, best_sim);
                }
            }
            t_recog_total = now_ms() - r0;

            static int log_counter = 0;
            if (++log_counter % 15 == 0 && !faces.empty() &&
                Logger::instance().enabled(LogLevel::DEBUG)) {
                // Per-frame detail is DEBUG-only (hot path). No PII (R7):
                // reference subjects by resident_id / track_id, never by name.
                std::string line;
                char        seg[64];
                for (size_t f = 0; f < faces.size(); ++f) {
                    const auto& L = face_labels[f];
                    std::snprintf(seg, sizeof(seg), " f%zu={rid=%lld,%.2f,%c,tid=%d}", f,
                                  (long long)L.resident_id, L.sim, L.stat, L.track_id);
                    line += seg;
                }
                LOG_DEBUG("recog", "frame %d:%s", frame_id, line.c_str());
            }
        }

        // ---- Interaction state machine + match_events (resident-db mode) ----
        // Build one subject per visible face. subject_key:
        //   - tracker on : the face's track_id (stable across frames)
        //   - tracker off: the single largest face gets key 0 (others ignored,
        //                  a cabin only greets the person in front of it)
        // MatchResult resident_id/similarity come directly from TrackView's
        // latched identity on cached frames; there is no parallel name-keyed map.
        bool metrics_event = false;
        if (use_resident_db) {
            if (floor_calls) {
                std::vector<int> present_subjects;
                if (tracker) {
                    present_subjects.reserve(track_views.size());
                    for (const TrackView& track : track_views) {
                        if (track.state == ByteTrackState::Tracked ||
                            track.state == ByteTrackState::Lost)
                            present_subjects.push_back(track.id);
                    }
                    recog_acc.prune_inactive(present_subjects);
                } else if (!faces.empty()) {
                    present_subjects.push_back(0);
                }
                floor_calls->on_presence(present_subjects, tracker_frame.timestamp_ms);
            } else if (tracker && recog_acc.tracked_count() > 0) {
                std::vector<int> alive_tids;
                alive_tids.reserve(track_views.size());
                for (const TrackView& track : track_views) {
                    if (track.state == ByteTrackState::Tracked ||
                        track.state == ByteTrackState::Lost) {
                        alive_tids.push_back(track.id);
                    }
                }
                recog_acc.prune_inactive(alive_tids);
            }
            subjects.clear();
            for (size_t f = 0; f < faces.size(); ++f) {
                const FaceLabel& L = face_labels[f];
                int              subject_key;
                if (use_tracker) {
                    if (L.track_id < 0) continue; // orphan face, no stable key
                    subject_key = L.track_id;
                } else {
                    if ((int)f != best_face_idx) continue; // only the largest face
                    subject_key = 0;
                }

                MatchResult mr;
                mr.similarity  = L.sim;
                mr.resident_id = L.resident_id;
                subjects.emplace_back(subject_key, mr);
            }

            auto outcomes = interaction.update(subjects, now_ms());
            for (const auto& oc : outcomes) {
                MatchEvent ev;
                ev.cabin_id   = cfg.cabin_id;
                ev.similarity = oc.similarity;
                ev.latency_ms = (int)std::lround(t_recog_total);
                if (oc.confirmed) {
                    metrics_event = true;
                    if (adaptive && tracker) confirmed_track_ids.insert(oc.subject_key);
                    ev.resident_id = oc.resident_id;
                    ev.action      = "matched";
                    auto it        = resident_by_id.find(oc.resident_id);
                    int  hf =
                        (it != resident_by_id.end()) ? it->second.home_floor : HOME_FLOOR_UNSET;
                    int sf = (it != resident_by_id.end()) ? it->second.secondary_floor
                                                          : SECONDARY_FLOOR_UNSET;
                    // A queue admission is not evidence that the board accepted a
                    // floor.  FloorCallCoordinator emits the later transport state.
                    ev.floor_selected = 0;
                    if (floor_calls) {
                        const CabinFloorContext floor_ctx =
                            cabin_floor_tracker.snapshot(tracker_frame.timestamp_ms);
                        floor_calls->on_confirmed(oc.subject_key, oc.resident_id, hf, sf, floor_ctx,
                                                  oc.similarity, tracker_frame.timestamp_ms);
                    }
                    if (traffic_enabled && use_tracker) {
                        trip_assembler->on_resident_confirmed(oc.subject_key, oc.resident_id,
                                                              oc.similarity,
                                                              tracker_frame.timestamp_ms);
                    }
                    resident_db.log_event(ev);
                    resident_db.touch_resident(oc.resident_id);
                    // No PII (R7): log resident_id + floor only, never the name.
                    LOG_INFO("event",
                             "CONFIRMED resident_id=%lld sim=%.2f home_floor=%d "
                             "secondary_floor=%d%s%s",
                             (long long)oc.resident_id, oc.similarity, hf, sf,
                             (hf < 0 && sf < 0) ? " [no floor -> greet only]" : "",
                             floor_calls ? " [floor decision delegated]" : "");
                    // Notify Edge Core (spec edge-core-uds, 0x1001). 20002 = ext_id,
                    // fallback to_string(resident_id) (R7.3). name goes on the socket
                    // (business), never into the log above (PII stays out of logs).
                    if (edge) {
                        std::string id_str =
                            (it != resident_by_id.end() && !it->second.ext_id.empty())
                                ? it->second.ext_id
                                : std::to_string(oc.resident_id);
                        std::string name = (it != resident_by_id.end()) ? it->second.name : "";
                        edge->send_recog(id_str, name, hf, oc.similarity, (int64_t)now_ms());
                    }
                } else if (oc.unknown) {
                    metrics_event  = true;
                    ev.resident_id = -1; // NULL
                    ev.action      = "unknown";
                    resident_db.log_event(ev);
                    LOG_INFO("event", "UNKNOWN subject_key=%d sim=%.2f", oc.subject_key,
                             oc.similarity);
                    if (edge) edge->send_unknown(oc.similarity, (int64_t)now_ms());
                }
            }
        }
        double t5 = now_ms();
        poll_and_publish_traffic(t5);

        ++frames_since_report;
        double       now                 = now_ms();
        const double metrics_interval_ms = cfg.preview ? 500.0 : 30000.0;
        if (metrics_event || now - last_report > metrics_interval_ms) {
            const int window_frames   = frames_since_report;
            fps                       = frames_since_report * 1000.0 / (now - last_report);
            last_report               = now;
            frames_since_report       = 0;
            char occupancy_suffix[32] = {};
            if (occupancy_counter) {
                const char* mark =
                    occ_update.confidence == OccupancyConfidence::Uncertain ? "?" : "";
                std::snprintf(occupancy_suffix, sizeof(occupancy_suffix), " occ=%d%s",
                              occ_update.count, mark);
            }
            if (use_tracker) {
                if (cfg.preview) {
                    LOG_DEBUG("frame",
                              "%d fps=%.1f cap=%.1f pre=%.1f yolo=%.1f scrfd=%.1f "
                              "recog=%.1f faces=%zu tracked=%d active=%d%s",
                              frame_id, fps, t1 - t0, t2 - t1, t_yolo, t4 - t3, t_recog_total,
                              faces.size(), tracker->tracked_count(), tracker->active_count(),
                              occupancy_suffix);
                } else {
                    LOG_INFO("metrics",
                             "frame=%d fps=%.1f cap=%.1f pre=%.1f yolo=%.1f "
                             "scrfd=%.1f recog=%.1f faces=%zu tracked=%d active=%d%s",
                             frame_id, fps, t1 - t0, t2 - t1, t_yolo, t4 - t3, t_recog_total,
                             faces.size(), tracker->tracked_count(), tracker->active_count(),
                             occupancy_suffix);
                }
            } else if (cfg.preview) {
                LOG_DEBUG("frame",
                          "%d fps=%.1f cap=%.1f pre=%.1f npu=%.1f post=%.1f "
                          "recog=%.1f faces=%zu%s",
                          frame_id, fps, t1 - t0, t2 - t1, t4 - t3, 0.0, t_recog_total,
                          faces.size(), occupancy_suffix);
            } else {
                LOG_INFO("metrics",
                         "frame=%d fps=%.1f cap=%.1f pre=%.1f npu=%.1f "
                         "post=%.1f recog=%.1f faces=%zu%s",
                         frame_id, fps, t1 - t0, t2 - t1, t4 - t3, 0.0, t_recog_total, faces.size(),
                         occupancy_suffix);
            }
            if (adaptive && !cfg.preview) {
                LOG_INFO("scheduler",
                         "window_frames=%d yolo_runs=%llu scrfd_runs=%llu recog_runs=%llu state=%s",
                         window_frames, (unsigned long long)yolo_runs,
                         (unsigned long long)face_runs, (unsigned long long)recog_runs,
                         door_inference_state_name(previous_door_state));
            }
            yolo_runs = face_runs = recog_runs = 0;
        }
        double t6 = now_ms();
        if (cfg.preview) {
            if (occupancy_counter) {
                draw_counting_zones(frame, occupancy_counter->config(), frame.cols, frame.rows, ui);
            }
            // Prefer drawing tracks (if enabled) over raw face bboxes for stability.
            if (use_tracker) {
                const auto active_tracks = tracker->active_tracks();
                draw_tracker_overlay(frame, active_tracks, faces, resident_by_id, ui,
                                     use_resident_db);
                if (occupancy_counter) {
                    draw_counting_anchors(frame, occupancy_counter->config(), active_tracks,
                                          frame.cols, frame.rows, ui);
                }
            } else {
                draw_scrfd_overlay(frame, faces, face_labels, resident_by_id, ui, recog_enabled,
                                   use_resident_db);
            }

            char hud[192];
            if (use_tracker) {
                std::snprintf(hud, sizeof(hud),
                              "FPS %.1f | cap %.1f pre %.1f yolo %.1f scrfd %.1f recog %.1f | "
                              "tracked %d active %d",
                              fps, t1 - t0, t2 - t1, t_yolo, t4 - t3, t_recog_total,
                              tracker->tracked_count(), tracker->active_count());
            } else {
                std::snprintf(hud, sizeof(hud),
                              "FPS %.1f | cap %.1f pre %.1f npu %.1f recog %.1f | faces %zu", fps,
                              t1 - t0, t2 - t1, t4 - t3, t_recog_total, faces.size());
            }
            append_occupancy_hud(hud, sizeof(hud), occupancy_counter != nullptr, occ_update.count,
                                 occ_update.confidence == OccupancyConfidence::Uncertain);
            draw_hud(frame, hud, ui);

            {
                std::lock_guard<std::mutex> lk(disp_slot.mtx);
                frame.copyTo(disp_slot.latest);
                disp_slot.seq++;
            }
            disp_slot.cv_new.notify_one();
            t6 = now_ms();
        }

        if (frame_id >= 3) {
            s_cap.add(t1 - t0);
            s_pre.add(t2 - t1);
            if (use_tracker && t_yolo > 0) s_yolo.add(t_yolo);
            if (run_face) s_scrfd.add(t4 - t3);
            s_recog.add(t_recog_total);
            s_draw.add(t6 - t5);
            s_e2e.add(t6 - t0);
        }
        ++frame_id;
        if (g_stop.load()) break;
        if (cfg.max_frames > 0 && frame_id >= cfg.max_frames) break;
    }

    if (traffic_enabled) {
        traffic_capture_enabled.store(false);
        register_capture_enabled.store(false);
        const double stop_ms = now_ms();
        drain_traffic_inputs(stop_ms);
        const ElevatorStepResult esd = elevator_state->shutdown(stop_ms);
        const CallStepResult     csd =
            call_tracker->shutdown(elevator_state->primary_timeline().recent_stops(),
                                   elevator_state->secondary_timeline().recent_stops(), stop_ms);
        trip_assembler->on_auto_call_confirmations(csd.auto_confirmations);
        trip_assembler->on_completed_calls(csd.completed_car_calls, csd.completed_hall_calls,
                                           stop_ms);
        traffic_writer->enqueue_calls(csd);
        traffic_writer->enqueue_assembler_output(trip_assembler->on_timeline_events(
            esd.primary_events, occ_update.count, occ_update.confidence, stop_ms));
        traffic_writer->enqueue_assembler_output(trip_assembler->shutdown(stop_ms));
        LOG_INFO("traffic", "flushing traffic writer (dropped=%llu errors=%llu)",
                 (unsigned long long)traffic_writer->dropped_count(),
                 (unsigned long long)traffic_writer->write_error_count());
        traffic_writer->close();
    }

    animal_writer.close();
    event_recorder.close();
    system_metrics.stop();

    // ---- Summary (benchmark report — user-facing table) ------------------
    double run_secs = (now_ms() - run_start) / 1000.0;
    print_benchmark_summary(run_secs, frame_id, use_tracker, cfg.person_every, s_cap, s_pre, s_yolo,
                            s_scrfd, s_recog, s_draw, s_e2e);

    LOG_INFO("main", "stopping capture thread");
    shutdown_capture();

    if (cfg.preview) {
        LOG_INFO("main", "stopping display thread");
        {
            std::lock_guard<std::mutex> lk(disp_slot.mtx);
            disp_slot.stop = true;
        }
        disp_slot.cv_new.notify_all();
        if (disp_th.joinable()) disp_th.join();
    }

    if (edge) {
        LOG_INFO("edge", "closing EdgeClient (sent=%llu dropped=%llu)",
                 (unsigned long long)edge->sent(), (unsigned long long)edge->dropped());
        edge->close();
    }
    if (iot_socket) {
        iot_socket->close();
        LOG_INFO(
            "socketio", "closed floor-call client sent=%llu acked=%llu failed=%llu dropped=%llu",
            (unsigned long long)iot_socket->sent(), (unsigned long long)iot_socket->acked(),
            (unsigned long long)iot_socket->failed(), (unsigned long long)iot_socket->dropped());
    }

    if (use_resident_db) {
        if (catalog_reloader.enabled()) {
            const auto& rs = catalog_reloader.stats();
            LOG_INFO("db-reload",
                     "closing generation=%llu polls=%llu version_changes=%llu "
                     "full_scans=%llu content_changes=%llu matcher_builds=%llu "
                     "success=%llu failure=%llu",
                     (unsigned long long)catalog_reloader.generation(),
                     (unsigned long long)rs.polls, (unsigned long long)rs.version_changes,
                     (unsigned long long)rs.full_scans, (unsigned long long)rs.content_changes,
                     (unsigned long long)rs.matcher_builds, (unsigned long long)rs.reload_success,
                     (unsigned long long)rs.reload_failure);
            catalog_reloader.close();
        }
        LOG_INFO("db", "flushing resident-db event writer");
        resident_db.close();
    }
    if (occupancy_counter && occupancy_holder) {
        occupancy_holder->request_save(occupancy_counter->count(), occupancy_counter->confidence());
        occupancy_holder->close();
    }

    LOG_INFO("main", "destroying NPU contexts");
    delete recognizer;
    if (yolo_ctx) awnn_destroy(yolo_ctx);
    awnn_destroy(det_ctx);
    awnn_uninit();
    Logger::instance().shutdown();
    return 0;
}
