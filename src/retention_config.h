#pragma once

// Retention periods for the personal-data stores listed in
// .kiro/specs/face-data-retention (RET-R1). Every value is a PROPOSAL from SC
// Analyst, not yet approved by anh Sy or legal counsel. They are not hard-coded
// where they are used: the struct defaults mirror config/retention.json, and
// --retention-config PATH overrides them. A value of 0 means "do not apply".
//
// This purge worker is opt-in (it only starts when --retention-config is passed). It is not
// the only deletion in the app: the older hourly purge in TrafficLogWriter (730/90/30 days and
// a 5 GB face cap, set by --traffic-retention-days etc.) runs whenever traffic logging is on.

#include <string>

struct RetentionConfig {
    // S3 residents.db match_events (schema.sql documents 30 days).
    int match_events_days         = 30;
    int match_event_snapshot_days = 7; // snapshot BLOB only; the row stays until match_events_days

    // S7 traffic_faces/<utc date>/<trip_key>.png, and passenger_trips.face_image.
    int trip_face_image_days = 30;
    // S8 passenger_trips.face_embedding, separate from the row itself.
    int trip_embedding_days = 90;
    // S9 passenger_trips rows (today's --traffic-retention-days).
    int trip_days = 730;
    // S10 visitor_embeddings (today's --visitor-retention-days).
    int visitor_embedding_days = 90;
    // S11 admin_audit.
    int audit_days = 730;
    // S12 --record-dir videos and S13 recordings/animals images (by file mtime).
    int record_video_days    = 7;
    int animal_snapshot_days = 30;

    // RET-R3
    int inactive_resident_days = 30;  // active = 0 for this long => purged like RES-R1
    int stale_resident_days    = 365; // not recognised for this long => reported only (D3)

    // RES-R4 / D4: match_events left with resident_id NULL by ON DELETE SET NULL.
    bool delete_orphan_match_events = true;

    // RET-R2
    int batch_rows     = 500;  // rows per transaction
    int interval_s     = 3600; // worker period
    int face_scan_rows = 2000; // rows checked per run for face_image files that vanished
};

// Missing keys keep the defaults. Unknown keys are ignored. Returns false (and
// leaves `out` untouched) for unreadable/invalid JSON or an out-of-range value.
bool load_retention_config(const std::string& path, RetentionConfig& out, std::string& error);
bool validate_retention_config(const RetentionConfig& cfg, std::string& error);
