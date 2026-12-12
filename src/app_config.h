#pragma once

#include "tracker_types.h"

#include <cstdint>
#include <string>

enum class TrafficSaveFaces : std::uint8_t { Off = 0, Visitors, All };

// Application configuration parsed from the CLI (spec main-cpp-refactor,
// Config_Module). Every field's default is byte-for-byte identical to the
// Baseline main.cpp inline defaults. The const char* paths point into argv
// (no ownership), exactly as the Baseline.
struct AppConfig {
    const char* det_model_path    = "model/face_det/scrfd_2.5g_bnkps640_uint8_a733.nb";
    const char* recog_model_path  = nullptr;
    const char* face_db_path      = nullptr;
    const char* resident_db_path  = nullptr;
    const char* person_model_path = nullptr;
    const char* source_url        = nullptr;
    const char* custom_pipeline   = nullptr;
    const char* edge_socket       = nullptr; // UDS path to Edge Core ("" / null = disabled)
    const char* iot_ws            = nullptr; // IoT Core Socket.IO endpoint; null = disabled
    const char* iot_device_code   = "2026010900100098";
    const char* iot_floor_address = "8193-2";
    const char* iot_request_id    = "ai-core";
    const char* record_dir        = nullptr; // Person-triggered raw video; null = disabled
    const char* animal_dir        = "recordings/animals"; // Animal alert snapshots; "" = disabled

    int         cam_id                       = 0;
    int         max_frames                   = 0;
    int         recog_dim                    = 512;
    int         gst_latency_ms               = 100;
    int         reconnect_min_ms             = 500;   // RTSP reconnect backoff floor
    int         reconnect_max_ms             = 10000; // RTSP reconnect backoff ceiling
    int         person_every                 = 1;
    int         track_max_miss               = 30;
    int         track_lost_ms                = 1200;
    int         record_pre_ms                = 1000;
    int         record_empty_ms              = 3000;
    int         record_width                 = 960;
    int         floor_session_empty_ms       = 5000;
    int         floor_command_ttl_ms         = 5000;
    int         floor_ack_timeout_ms         = 3000;
    int         floor_max_commands_per_visit = 16;
    int         recog_retry                  = 90;
    int         resident_reload_ms      = 1000; // SQLite resident/embedding hot-reload; 0=disabled
    int         cabin_id                = 1;
    int         confirm_streak          = 5;
    double      cooldown_ms             = 3000.0;
    double      unknown_after_ms        = 2000.0;
    double      record_fps              = 15.0;
    float       track_iou               = 0.3f;
    float       person_thr              = 0.5f;
    float       person_low_thr          = 0.1f;
    float       animal_thr              = 0.8f; // cat/dog alert score threshold (independent)
    float       ui_scale_override       = 0.0f; // 0 = auto (scale by frame.rows / 480)
    bool        recog_rgb               = true;
    bool        preview                 = true;
    bool        fullscreen              = true;
    float       match_threshold         = 0.35f;
    float       match_margin            = 0.06f; // top-1 vs top-2 resident margin (0 disables)
    int         min_confirm_hits        = 2;     // independent recog hits before latching track
    TrackerMode tracker_mode            = TrackerMode::Greedy;
    bool        track_conflict_recovery = false;
    bool adaptive_inference = true; // automatic door gating when --iot-ws and YOLO are configured

    const char* occupancy_config_path = nullptr; // counting-zone JSON config (disabled if null)
    const char* occupancy_state_path  = nullptr; // persistent occupancy state JSON

    // SOS-1 (cabin-occupancy OCC-R7..R9, sos1-pet-alone PET-R4). The JSON holds
    // every threshold; the two CLI values below override it when passed.
    const char* sos1_config_path   = nullptr; // config/sos1_pet_alone.json (defaults if null)
    double      pet_alone_hold_s   = -1.0;    // <0 = not passed, use the JSON/default value
    int         pet_alone_enable   = -1;      // -1 = not passed, 0 = off, 1 = on

    // SOS-2 fall detection (sos2-fall-detection FALL-R6.1). Thresholds live in the
    // JSON; the CLI values below override it when passed.
    const char* fall_config_path = nullptr; // config/fall_detection.json (defaults if null)
    int         fall_enable      = -1;      // -1 = not passed, 0 = off, 1 = on
    double      fall_stop_hold_s = -1.0;    // <0 = not passed; stopped-cabin seconds before a report

    const char*      traffic_db_path            = nullptr; // traffic SQLite DB (disabled if null)
    int              elevator_slave             = 2;
    bool             traffic_visitor_reid       = false;
    TrafficSaveFaces traffic_save_faces         = TrafficSaveFaces::Off;
    int              traffic_retention_days     = 730;
    int              visitor_retention_days     = 90;
    int              face_retention_days        = 30;
    int              traffic_min_free_mb        = 4096;
    int              traffic_floor_min          = 0;
    int              traffic_floor_max          = 9;
    int              traffic_floor_tolerance_ms = 10000;
    int              traffic_run_timeout_ms     = 60000;
    int              traffic_call_confirm_ms    = 15000;
    int              traffic_cabin_capacity     = 14; // ~1000 kg (anh Sy, 07/12)

    // The greedy fallback consumes only high-confidence detections. ByteTrack
    // needs the low tier for its second association pass.
    float person_decode_threshold() const {
        return tracker_mode == TrackerMode::Byte ? person_low_thr : person_thr;
    }

    // Which Nhóm A params the user ACTUALLY passed on the CLI (spec
    // cabin-runtime-config, R3.2). Lets main build CliOverrides so a CLI value
    // overrides the DB only when truly supplied — not when it merely equals a
    // default. Set by parse_args; the value lives in the field above.
    struct Passed {
        bool source         = false;
        bool gst_latency    = false;
        bool match_thr      = false;
        bool confirm_streak = false;
        bool cooldown       = false;
        bool unknown_after  = false;
        bool reconnect_min  = false;
        bool reconnect_max  = false;
    } passed;
};

// Prints the Baseline usage text (byte-for-byte) to stderr.
void print_usage(const char* prog);

// Parse argv into cfg using the exact Baseline argv loop. On -h/--help the
// usage is printed here (to stderr) and help_requested is set true; the caller
// (main) then returns exit code 0, preserving exit-code ownership in main.
struct ParseResult {
    bool help_requested = false;
    bool invalid_args   = false;
};
ParseResult parse_args(int argc, char** argv, AppConfig& cfg);

// Returns an empty path when occupancy is disabled; otherwise the explicit
// state path or the default <occupancy-config>.state path.
std::string resolve_occupancy_state_path(const AppConfig& cfg);
