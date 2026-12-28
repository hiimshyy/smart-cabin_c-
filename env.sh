# Environment + shell functions cho SCRFD + MobileFaceNet demo (A733)
#
# CÁCH DÙNG:
#   source env.sh                          (chỉ session hiện tại)
#   echo "source $(pwd)/env.sh" >> ~/.bashrc   (áp vĩnh viễn)
#
# Sau khi source, có các lệnh:
#   --- VẬN HÀNH cabin thật (SQLite: tầng + tên chào + audit log) ---
#   face_cabin [URL] [DB] [THR]  — realtime vận hành qua RTSP (YOLO+tracker+SQLite)
#                                  URL: tham số > $FACE_CABIN_RTSP_URL (web local config)
#   face_residents [DB]          — liệt kê residents trong SQLite
#   face_events [DB] [N]         — xem N match_events gần nhất (default 20)
#   face_set_resident NAME [--floor N] [--greeting STR] [--role ...] [...] — cập nhật 1 resident
#
#   --- Quản lý dữ liệu (enroll → SQLite residents.db) ---
#   face_capture NAME [COUNT]    — chụp N frames (default 5)
#   face_add NAME IMG [IMG..]    — thêm 1 người vào SQLite (--merge/--replace)
#   face_enroll [DIR] [DB]       — enroll folder → SQLite (mỗi ảnh 1 embedding)
#   face_detect                  — detect-only (không recognition)
#
#   --- DEV / test (đọc residents.db) ---
#   face_usb [DB] [THR]          — realtime trên USB cam (dev; YOLO+tracker)
#   face_run_lite [DB] [THR]     — realtime SCRFD-only (không tracker)
#   face_run_rtsp URL [DB] [THR] — realtime RTSP (dev)
#   face_bench [N]               — bench full pipeline (USB)
#   face_bench_lite [N]          — bench SCRFD-only (USB)
#   face_bench_rtsp URL [N]      — bench RTSP
#
#   --- Tiện ích ---
#   face_ls                      — liệt kê DB (.db) và enroll folders
#   face_help                    — in help này

# ---- Path setup ----
export FACE_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
export FACE_DET_MODEL="$FACE_ROOT/model/face_det/scrfd_2.5g_bnkps640_uint8_a733.nb"
export FACE_RECOG_MODEL="$FACE_ROOT/model/face_recog/w600k_mbf_uint8_a733.nb"
export FACE_PERSON_MODEL="$FACE_ROOT/model/person_det/yolov5s_rt_uint8_a733.nb"
export FACE_TRACKER_MODE="${FACE_TRACKER_MODE:-byte}"
export FACE_PERSON_THR="${FACE_PERSON_THR:-0.5}"
export FACE_PERSON_LOW_THR="${FACE_PERSON_LOW_THR:-0.1}"
# Ngưỡng tin cậy riêng cho cảnh báo động vật (chó/mèo), độc lập với person.
export FACE_ANIMAL_THR="${FACE_ANIMAL_THR:-0.8}"
export FACE_TRACK_LOST_MS="${FACE_TRACK_LOST_MS:-1200}"
# SOS-1 pet-alone rule + occupancy guard. Thresholds live in the JSON
# (FACE_SOS1_CONFIG); FACE_PET_ALONE_HOLD_S / FACE_PET_ALONE_ENABLE override it
# only when set (empty = use the JSON/default value).
export FACE_SOS1_CONFIG="${FACE_SOS1_CONFIG:-$FACE_ROOT/config/sos1_pet_alone.json}"
export FACE_PET_ALONE_HOLD_S="${FACE_PET_ALONE_HOLD_S-}"
export FACE_PET_ALONE_ENABLE="${FACE_PET_ALONE_ENABLE-}"
# SOS-2 fall detection. Thresholds live in the JSON (FACE_FALL_CONFIG);
# FACE_FALL_ENABLE (0|1) and FACE_FALL_STOP_HOLD_S (seconds the cabin stays stopped after a trip, sweep 20..60)
# override it only when set (empty = use the JSON/default value).
# For a 15 fps file replay use config/fall_detection_replay.json (200 ms sampling).
export FACE_FALL_CONFIG="${FACE_FALL_CONFIG:-$FACE_ROOT/config/fall_detection.json}"
export FACE_FALL_ENABLE="${FACE_FALL_ENABLE-}"
export FACE_FALL_STOP_HOLD_S="${FACE_FALL_STOP_HOLD_S-}"
# This installation serves physical cabin/elevator 2.
export FACE_CABIN_ID="${FACE_CABIN_ID:-2}"
# Direct floor-call Socket.IO is opt-in for manual runs. The production
# systemd unit explicitly enables it so door-gated adaptive inference works.
export FACE_CABIN_SOCKETIO="${FACE_CABIN_SOCKETIO:-0}"
# FACE_EVENT_WS remains a compatibility fallback for earlier local setup.
export FACE_IOT_WS="${FACE_IOT_WS-${FACE_EVENT_WS:-}}"
export FACE_IOT_DEVICE_CODE="${FACE_IOT_DEVICE_CODE:-2026010900100098}"
# Elevator/slave 2. Also migrate the previous default retained by an already-sourced shell.
if [ -z "${FACE_IOT_FLOOR_ADDRESS:-}" ] || [ "$FACE_IOT_FLOOR_ADDRESS" = "8193-1" ]; then
    export FACE_IOT_FLOOR_ADDRESS="8193-2"
fi
export FACE_IOT_REQUEST_ID="${FACE_IOT_REQUEST_ID:-ai-core}"
export FACE_ADAPTIVE_INFERENCE="${FACE_ADAPTIVE_INFERENCE:-1}"
export FACE_DB_DIR="$FACE_ROOT/db"
export FACE_RESIDENT_DB="$FACE_DB_DIR/residents.db"
export FACE_SCHEMA="$FACE_DB_DIR/schema.sql"
export FACE_FACES_DIR="$FACE_ROOT/faces"

# RTSP URL của cabin thật.
# Thứ tự ưu tiên khi chạy face_cabin:
#   1) URL truyền tay:  face_cabin rtsp://...      (để test nhiều camera)
#   2) $FACE_CABIN_RTSP_URL nếu được export
#   3) Tự lấy từ PostgreSQL (elevator_cameras) qua scripts/get_camera_url.js
#      -> đây là nguồn config chính khi vận hành: cấu hình camera ở web, chạy
#         'face_cabin' không tham số là tự nạp.
export FACE_CABIN_RTSP_URL="${FACE_CABIN_RTSP_URL:-}"

# This installation uses PostgreSQL camera row #6 (slave/elevator 2).
# Override with another camera_id or #<dbId> only for an explicit test.
export FACE_CAMERA_SELECT="${FACE_CAMERA_SELECT:-#6}"
# node_modules chứa 'pg' cho get_camera_url.js — của face_core (edge_elevator đã gỡ 06/10).
# Thay luôn giá trị cũ đang còn trong shell nếu thư mục/module đó không còn tồn tại.
if [ -z "${FACE_PG_NODE_PATH:-}" ] || [ ! -f "$FACE_PG_NODE_PATH/pg/package.json" ]; then
    export FACE_PG_NODE_PATH="/edge/face_core/node_modules"
fi

# Chạy thủ công sau `source env.sh` phải ghi thẳng vào thư mục user-writable,
# tránh warning fallback từ /var/log. Service có thể override biến này.
export FACE_CABIN_LOG_DIR="${FACE_CABIN_LOG_DIR:-$FACE_ROOT/logs}"
mkdir -p "$FACE_CABIN_LOG_DIR" 2>/dev/null || true

# Recording is disabled by default to match the production service. Set
# FACE_RECORD_DIR to a writable path before sourcing env.sh to enable it.
export FACE_RECORD_DIR="${FACE_RECORD_DIR-}"
export FACE_RECORD_PRE_MS="${FACE_RECORD_PRE_MS:-1000}"
export FACE_RECORD_EMPTY_MS="${FACE_RECORD_EMPTY_MS:-3000}"
export FACE_RECORD_FPS="${FACE_RECORD_FPS:-15}"
export FACE_RECORD_WIDTH="${FACE_RECORD_WIDTH:-960}"

# Counting-zone config (per camera) + persistent occupancy state.
export FACE_OCCUPANCY_CONFIG_DIR="${FACE_OCCUPANCY_CONFIG_DIR:-$FACE_ROOT/config}"
export FACE_OCCUPANCY_STATE_DIR="${FACE_OCCUPANCY_STATE_DIR:-$FACE_ROOT/db}"
mkdir -p "$FACE_OCCUPANCY_CONFIG_DIR" 2>/dev/null || true

# Elevator traffic log (opt-in: set FACE_TRAFFIC_DB="$FACE_DB_DIR/traffic.db" to enable).
export FACE_TRAFFIC_DB="${FACE_TRAFFIC_DB-}"
export FACE_ELEVATOR_SLAVE="${FACE_ELEVATOR_SLAVE:-$FACE_CABIN_ID}"
export FACE_TRAFFIC_VISITOR_REID="${FACE_TRAFFIC_VISITOR_REID:-0}"
export FACE_TRAFFIC_SAVE_FACES="${FACE_TRAFFIC_SAVE_FACES:-off}"
export FACE_TRAFFIC_FACE_RETENTION_DAYS="${FACE_TRAFFIC_FACE_RETENTION_DAYS:-90}"
export FACE_TRAFFIC_FLOOR_MIN="${FACE_TRAFFIC_FLOOR_MIN:-0}"
export FACE_TRAFFIC_FLOOR_MAX="${FACE_TRAFFIC_FLOOR_MAX:-9}"

# X11 display. Disable MIT-SHM because forwarded displays such as MobaXterm
# cannot share local X11 memory segments with the application process.
[ -z "$DISPLAY" ] && export DISPLAY=:0.0
[ -z "$XAUTHORITY" ] && export XAUTHORITY="$HOME/.Xauthority"
export QT_X11_NO_MITSHM="${QT_X11_NO_MITSHM:-1}"

# Silence benign OpenCV/GStreamer warnings on RTSP
[ -z "$OPENCV_LOG_LEVEL" ] && export OPENCV_LOG_LEVEL=ERROR

# ============================================================
#  VẬN HÀNH cabin thật (RTSP + SQLite: tầng + tên chào + audit)
# ============================================================

# Vận hành đầy đủ qua RTSP: YOLO person + tracker + SCRFD + recog + SQLite audit.
# URL nguồn: tham số $1 > $FACE_CABIN_RTSP_URL > PostgreSQL config (elevator_cameras).
face_cabin() {
    local url="${1:-$FACE_CABIN_RTSP_URL}"
    local db="${2:-$FACE_RESIDENT_DB}"
    local thr="${3:-${FACE_MATCH_THR:-}}"
    local lat="${4:-100}"
    local match_args=()
    local record_args=()
    local socketio_args=()
    local inference_args=()
    local occupancy_args=()
    local traffic_args=()
    local preview_args=()
    if [ -n "$thr" ]; then
        match_args+=(--match-thr "$thr")
    fi
    if [ -n "${FACE_MATCH_MARGIN:-}" ]; then
        match_args+=(--match-margin "$FACE_MATCH_MARGIN")
    fi
    if [ -n "${FACE_MIN_CONFIRM_HITS:-}" ]; then
        match_args+=(--min-confirm-hits "$FACE_MIN_CONFIRM_HITS")
    fi
    if [ "${FACE_CABIN_NO_PREVIEW:-0}" = "1" ]; then
        preview_args=(--no-preview)
    fi
    if [ -n "${FACE_RECORD_DIR:-}" ]; then
        record_args=(--record-dir "$FACE_RECORD_DIR"
                     --record-pre-ms "$FACE_RECORD_PRE_MS"
                     --record-empty-ms "$FACE_RECORD_EMPTY_MS"
                     --record-fps "$FACE_RECORD_FPS"
                     --record-width "$FACE_RECORD_WIDTH")
    fi
    if [ "${FACE_CABIN_SOCKETIO:-0}" = "1" ] && [ -n "${FACE_IOT_WS:-}" ]; then
        socketio_args=(--iot-ws "$FACE_IOT_WS"
                       --iot-device-code "$FACE_IOT_DEVICE_CODE"
                       --iot-floor-address "$FACE_IOT_FLOOR_ADDRESS"
                       --iot-request-id "$FACE_IOT_REQUEST_ID")
    fi
    if [ "${FACE_ADAPTIVE_INFERENCE:-1}" = "0" ]; then
        inference_args=(--no-adaptive-inference)
    fi
    local occ_config="$FACE_OCCUPANCY_CONFIG_DIR/occupancy_cam$FACE_CABIN_ID.json"
    local occ_state="$FACE_OCCUPANCY_STATE_DIR/occupancy_state_cam$FACE_CABIN_ID.json"
    if [ -f "$occ_config" ]; then
        occupancy_args=(--occupancy-config "$occ_config" --occupancy-state "$occ_state")
        if [ -f "$FACE_SOS1_CONFIG" ]; then
            occupancy_args+=(--sos1-config "$FACE_SOS1_CONFIG")
        fi
        if [ -n "${FACE_PET_ALONE_HOLD_S:-}" ]; then
            occupancy_args+=(--pet-alone-hold-s "$FACE_PET_ALONE_HOLD_S")
        fi
        if [ -n "${FACE_PET_ALONE_ENABLE:-}" ]; then
            occupancy_args+=(--pet-alone-enable "$FACE_PET_ALONE_ENABLE")
        fi
    fi
    local fall_args=()
    if [ -f "$FACE_FALL_CONFIG" ]; then
        fall_args+=(--fall-config "$FACE_FALL_CONFIG")
    fi
    if [ -n "${FACE_FALL_ENABLE:-}" ]; then
        fall_args+=(--fall-enable "$FACE_FALL_ENABLE")
    fi
    if [ -n "${FACE_FALL_STOP_HOLD_S:-}" ]; then
        fall_args+=(--fall-stop-hold-s "$FACE_FALL_STOP_HOLD_S")
    fi
    if [ -n "${FACE_TRAFFIC_DB:-}" ] && [ -f "$occ_config" ]; then
        traffic_args=(--traffic-db "$FACE_TRAFFIC_DB"
                      --elevator-slave "$FACE_ELEVATOR_SLAVE"
                      --traffic-visitor-reid "$FACE_TRAFFIC_VISITOR_REID"
                      --traffic-save-faces "$FACE_TRAFFIC_SAVE_FACES"
                      --face-retention-days "$FACE_TRAFFIC_FACE_RETENTION_DAYS"
                      --traffic-floor-min "$FACE_TRAFFIC_FLOOR_MIN"
                      --traffic-floor-max "$FACE_TRAFFIC_FLOOR_MAX")
    fi
    # Chưa có URL tay -> tự lấy từ PostgreSQL (camera cấu hình ở web).
    if [ -z "$url" ]; then
        url="$(NODE_PATH="$FACE_PG_NODE_PATH" node "$FACE_ROOT/scripts/get_camera_url.js" "$FACE_CAMERA_SELECT")"
        [ -n "$url" ] && echo "[face_cabin] Đã nạp camera URL từ PostgreSQL (credentials đã được ẩn)"
    fi
    if [ -z "$url" ]; then
        echo "Chưa có RTSP URL. Cách lấy URL (theo thứ tự ưu tiên):"
        echo "  1) truyền tay:   face_cabin rtsp://admin:pass@192.168.1.100:554/stream1"
        echo "  2) export biến:  export FACE_CABIN_RTSP_URL='rtsp://...'"
        echo "  3) cấu hình camera trên web (PostgreSQL) rồi chạy: face_cabin"
        echo "     (kiểm tra: node $FACE_ROOT/scripts/get_camera_url.js)"
        return 1
    fi
    (cd "$FACE_ROOT" && ./face_recog_app "$FACE_DET_MODEL" \
        --recog-model "$FACE_RECOG_MODEL" \
        --recog-dim 512 --recog-bgr \
        --resident-db "$db" --cabin-id "$FACE_CABIN_ID" \
        "${match_args[@]}" \
        --person-model "$FACE_PERSON_MODEL" \
        --tracker-mode "$FACE_TRACKER_MODE" \
        --person-thr "$FACE_PERSON_THR" \
        --person-low-thr "$FACE_PERSON_LOW_THR" \
        --animal-thr "$FACE_ANIMAL_THR" \
        --track-lost-ms "$FACE_TRACK_LOST_MS" \
        --source "$url" --gst-latency "$lat" \
        "${preview_args[@]}" \
        "${socketio_args[@]}" \
        "${inference_args[@]}" \
        "${occupancy_args[@]}" \
        "${fall_args[@]}" \
        "${traffic_args[@]}" \
        "${record_args[@]}")
}

# Liệt kê residents trong SQLite (id, tên, tầng, tên chào, số lần match).
face_residents() {
    local db="${1:-$FACE_RESIDENT_DB}"
    if [ ! -f "$db" ]; then echo "Không tìm thấy DB: $db"; return 1; fi
    sqlite3 -header -column "$db" \
        "SELECT id,name,home_floor,greeting_name,match_count,last_seen_at
         FROM residents ORDER BY id;"
}

# Xem N match_events gần nhất (audit log).
face_events() {
    local db="${1:-$FACE_RESIDENT_DB}"
    local n="${2:-20}"
    if [ ! -f "$db" ]; then echo "Không tìm thấy DB: $db"; return 1; fi
    sqlite3 -header -column "$db" \
        "SELECT id,ts,cabin_id,resident_id,ROUND(similarity,3) AS sim,
                action,floor_selected AS floor,latency_ms AS lat
         FROM match_events ORDER BY id DESC LIMIT $n;"
}

# Cập nhật thông tin 1 resident theo tên, dùng flag (gộp nhiều tool về 1 lệnh).
# Chỉ các flag được truyền mới bị UPDATE (partial update).
#   --floor N            home_floor (số; 0 = chưa đăng ký tầng)
#   --greeting STR       greeting_name ("bác Nga")
#   --apartment STR      apartment ("12A05")
#   --language vi|en     language
#   --role ROLE          resident|staff|vip|guest_regular
#   --active 0|1         1 = hoạt động, 0 = soft-delete
#   --notes STR          ghi chú
#   --db PATH            DB đích (default residents.db)
# Ví dụ: face_set_resident 'Cao Tien Sy' --floor 7 --greeting 'anh Sy' --role staff
face_set_resident() {
    if [ -z "$1" ]; then
        echo "Usage: face_set_resident NAME [--floor N] [--greeting STR] [--apartment STR]"
        echo "                              [--language vi|en] [--role ROLE] [--active 0|1]"
        echo "                              [--notes STR] [--db PATH]"
        echo "  ROLE: resident|staff|vip|guest_regular"
        echo "  Ví dụ: face_set_resident 'Cao Tien Sy' --floor 7 --greeting 'anh Sy'"
        return 1
    fi
    local name="$1"; shift
    local db="$FACE_RESIDENT_DB"
    local sets=()

    # SQL single-quote escaper.
    _sq() { printf "%s" "${1//\'/\'\'}"; }

    while [ $# -gt 0 ]; do
        case "$1" in
            --floor)
                if ! [[ "$2" =~ ^-?[0-9]+$ ]]; then echo "--floor cần số nguyên"; return 1; fi
                sets+=("home_floor=$2"); shift 2 ;;
            --greeting)
                sets+=("greeting_name='$(_sq "$2")'"); shift 2 ;;
            --apartment)
                sets+=("apartment='$(_sq "$2")'"); shift 2 ;;
            --language)
                if [ "$2" != "vi" ] && [ "$2" != "en" ]; then
                    echo "--language chỉ nhận 'vi' hoặc 'en'"; return 1; fi
                sets+=("language='$2'"); shift 2 ;;
            --role)
                case "$2" in
                    resident|staff|vip|guest_regular) ;;
                    *) echo "--role: resident|staff|vip|guest_regular"; return 1 ;;
                esac
                sets+=("role='$2'"); shift 2 ;;
            --active)
                if [ "$2" != "0" ] && [ "$2" != "1" ]; then echo "--active: 0 hoặc 1"; return 1; fi
                sets+=("active=$2"); shift 2 ;;
            --notes)
                sets+=("notes='$(_sq "$2")'"); shift 2 ;;
            --db)
                db="$2"; shift 2 ;;
            *)
                echo "Flag không hợp lệ: $1"; return 1 ;;
        esac
    done

    if [ ! -f "$db" ]; then echo "Không tìm thấy DB: $db"; return 1; fi
    if [ ${#sets[@]} -eq 0 ]; then
        echo "Chưa có flag nào để cập nhật. Xem: face_set_resident (không tham số)."
        return 1
    fi

    # Always bump updated_at (no trigger in schema).
    local name_sql; name_sql="$(_sq "$name")"
    local set_clause; set_clause="$(IFS=,; echo "${sets[*]}"),updated_at=CURRENT_TIMESTAMP"
    # UPDATE + changes() must run in the SAME sqlite3 session.
    local changed
    changed=$(sqlite3 "$db" \
        "UPDATE residents SET $set_clause WHERE name='$name_sql'; SELECT changes();")
    echo "Đã cập nhật $changed resident (name='$name': ${sets[*]})"
    face_residents "$db"
}

# ============================================================
#  Quản lý dữ liệu (enroll → SQLite residents.db)
# ============================================================

face_capture() {
    if [ -z "$1" ]; then
        echo "Usage: face_capture NAME [COUNT] [MIN_FACE_PX]"
        return 1
    fi
    local name="$1"
    local count="${2:-5}"
    local minface="${3:-100}"
    (cd "$FACE_ROOT" && ./capture_person \
        --name "$name" --count "$count" \
        --min-face-px "$minface" \
        --det-model "$FACE_DET_MODEL")
}

face_add() {
    if [ -z "$1" ] || [ -z "$2" ]; then
        echo "Usage: face_add NAME IMG [IMG ...] [--replace|--merge]"
        echo "  DB target (SQLite): $FACE_RESIDENT_DB"
        return 1
    fi
    local name="$1"; shift
    local images=()
    local flags=()
    for arg in "$@"; do
        case "$arg" in
            --replace|--merge) flags+=("$arg") ;;
            *)                 images+=(--image "$arg") ;;
        esac
    done
    (cd "$FACE_ROOT" && ./add_person \
        --name "$name" \
        "${images[@]}" \
        --db "$FACE_RESIDENT_DB" --schema "$FACE_SCHEMA" \
        --det-model "$FACE_DET_MODEL" \
        --recog-model "$FACE_RECOG_MODEL" \
        --recog-dim 512 --recog-bgr \
        "${flags[@]}")
}

face_enroll() {
    local dir="${1:-$FACE_FACES_DIR}"
    local db="${2:-$FACE_RESIDENT_DB}"
    (cd "$FACE_ROOT" && ./enroll_faces \
        --dir "$dir" --db "$db" --schema "$FACE_SCHEMA" \
        --det-model "$FACE_DET_MODEL" \
        --recog-model "$FACE_RECOG_MODEL" \
        --recog-dim 512 --recog-bgr)
    echo "Nhắc: enroll tạo resident home_floor=0 → dùng face_set_resident để gán tầng."
}

face_detect() {
    (cd "$FACE_ROOT" && ./face_recog_app "$FACE_DET_MODEL")
}

# ============================================================
#  DEV / test — đọc residents.db (SQLite là nguồn dữ liệu duy nhất)
#  USB chỉ để dev; cabin thật dùng face_cabin (RTSP).
# ============================================================

# Realtime trên USB cam (dev): YOLO person + tracker + SCRFD + recog + SQLite.
face_usb() {
    local db="${1:-$FACE_RESIDENT_DB}"
    local thr="${2:-${FACE_MATCH_THR:-}}"
    local match_args=()
    [ -n "$thr" ] && match_args+=(--match-thr "$thr")
    (cd "$FACE_ROOT" && ./face_recog_app "$FACE_DET_MODEL" \
        --recog-model "$FACE_RECOG_MODEL" \
        --recog-dim 512 --recog-bgr \
        --resident-db "$db" --cabin-id "$FACE_CABIN_ID" \
        "${match_args[@]}" \
        --person-model "$FACE_PERSON_MODEL" \
        --animal-thr "$FACE_ANIMAL_THR")
}

# SCRFD-only (không tracker) — nhanh hơn, scene không occlusion. USB.
face_run_lite() {
    local db="${1:-$FACE_RESIDENT_DB}"
    local thr="${2:-0.35}"
    (cd "$FACE_ROOT" && ./face_recog_app "$FACE_DET_MODEL" \
        --recog-model "$FACE_RECOG_MODEL" \
        --recog-dim 512 --recog-bgr \
        --resident-db "$db" --match-thr "$thr")
}

# Realtime qua RTSP (dev — URL bắt buộc truyền trực tiếp).
face_run_rtsp() {
    if [ -z "$1" ]; then
        echo "Usage: face_run_rtsp URL [DB] [THR] [LATENCY_MS]"
        echo "Example: face_run_rtsp rtsp://admin:pass@192.168.1.100:554/stream1"
        return 1
    fi
    local url="$1"
    local db="${2:-$FACE_RESIDENT_DB}"
    local thr="${3:-0.35}"
    local lat="${4:-100}"
    (cd "$FACE_ROOT" && ./face_recog_app "$FACE_DET_MODEL" \
        --recog-model "$FACE_RECOG_MODEL" \
        --recog-dim 512 --recog-bgr \
        --resident-db "$db" --match-thr "$thr" \
        --person-model "$FACE_PERSON_MODEL" \
        --animal-thr "$FACE_ANIMAL_THR" \
        --source "$url" --gst-latency "$lat")
}

face_bench() {
    local n="${1:-100}"
    (cd "$FACE_ROOT" && ./face_recog_app "$FACE_DET_MODEL" \
        --recog-model "$FACE_RECOG_MODEL" \
        --recog-dim 512 --recog-bgr \
        --resident-db "$FACE_RESIDENT_DB" --match-thr 0.35 \
        --person-model "$FACE_PERSON_MODEL" \
        --frames "$n")
}

face_bench_lite() {
    local n="${1:-100}"
    (cd "$FACE_ROOT" && ./face_recog_app "$FACE_DET_MODEL" \
        --recog-model "$FACE_RECOG_MODEL" \
        --recog-dim 512 --recog-bgr \
        --resident-db "$FACE_RESIDENT_DB" --match-thr 0.35 \
        --frames "$n")
}

face_bench_rtsp() {
    if [ -z "$1" ]; then
        echo "Usage: face_bench_rtsp URL [N_FRAMES] [DB]"
        return 1
    fi
    local url="$1"
    local n="${2:-100}"
    local db="${3:-$FACE_RESIDENT_DB}"
    (cd "$FACE_ROOT" && ./face_recog_app "$FACE_DET_MODEL" \
        --recog-model "$FACE_RECOG_MODEL" \
        --recog-dim 512 --recog-bgr \
        --resident-db "$db" --match-thr 0.35 \
        --person-model "$FACE_PERSON_MODEL" \
        --source "$url" \
        --frames "$n")
}

# ============================================================
#  Tiện ích
# ============================================================

face_ls() {
    echo "DB files in $FACE_DB_DIR:"
    ls -la "$FACE_DB_DIR"/*.fdb 2>/dev/null
    ls -la "$FACE_DB_DIR"/*.db  2>/dev/null
    echo ""
    echo "Enroll folders in $FACE_FACES_DIR:"
    ls -1 "$FACE_FACES_DIR" 2>/dev/null | while read n; do
        [ -d "$FACE_FACES_DIR/$n" ] && printf "  %-20s  %d ảnh\n" \
            "$n" "$(ls "$FACE_FACES_DIR/$n"/*.jpg 2>/dev/null | wc -l)"
    done
}

face_help() {
    cat <<'EOF'
==============================================================
 SCRFD + YOLO + MobileFaceNet — Face Recognition (A733)
==============================================================

 ┌─ VẬN HÀNH CABIN THẬT (RTSP + SQLite: tầng + tên chào + audit) ┐
   face_cabin [URL] [DB] [THR]    Live vận hành qua RTSP (YOLO+tracker+SQLite)
                                  URL: tham số > $FACE_CABIN_RTSP_URL (web config)
   face_residents [DB]            Liệt kê residents
   face_events [DB] [N]           Xem N match_events gần nhất
   face_set_resident NAME [FLAGS]
                                  Cập nhật resident (--floor/--greeting/--role/
                                  --apartment/--language/--active/--notes)
 └──────────────────────────────────────────────────────────────┘
   Đặt URL: export FACE_CABIN_RTSP_URL='rtsp://...' (web local ghi biến này),
   hoặc truyền trực tiếp: face_cabin rtsp://admin:pass@ip:554/stream1
   home_floor=0 = "chưa đăng ký tầng": vẫn chào tên, overlay hiện F?.
   FACE_CABIN_ID mặc định là 2 trên thiết bị này; đặt giá trị khác chỉ khi test cabin khác.
   FACE_TRACKER_MODE=byte|greedy (default byte), cùng các biến FACE_PERSON_THR,
   FACE_PERSON_LOW_THR và FACE_TRACK_LOST_MS để tinh chỉnh tracker.
   Auto-record raw vào $FACE_RECORD_DIR khi có người; mặc định recordings/.
   Đặt FACE_RECORD_DIR="" rồi source lại để tắt. PRE_MS=1000, EMPTY_MS=3000.

 ── Quản lý dữ liệu (enroll → SQLite residents.db) ──
   face_capture NAME [N] [MIN]    Chụp N frames của 1 người (ra folder)
   face_add NAME IMG [IMG...]     Thêm người vào SQLite (--merge/--replace)
   face_enroll [DIR] [DB]         Enroll folder → SQLite (mỗi ảnh 1 embedding)
   face_detect                    Detect-only (bỏ recognition)
     Enroll tạo resident home_floor=0 → dùng face_set_resident để gán tầng.

 ── DEV / test (đọc residents.db; USB chỉ để dev) ──
   face_usb [DB] [THR]            Live trên USB cam (YOLO+tracker)
   face_run_lite [DB] [THR]       Live SCRFD-only USB (nhanh hơn)
   face_run_rtsp URL [DB] [THR]   Live RTSP (URL truyền trực tiếp)
   face_bench [N]                 Bench full pipeline (USB)
   face_bench_lite [N]            Bench SCRFD-only (USB)
   face_bench_rtsp URL [N]        Bench RTSP

 ── Tiện ích ──
   face_ls                        Liệt kê DB (.db) và enroll folders

 ── Model default ──
   detect: model/face_det/scrfd_2.5g_bnkps640_uint8_a733.nb (SCRFD)
   person: model/person_det/yolov5s_rt_uint8_a733.nb (YOLOv5s COCO)
   recog : model/face_recog/w600k_mbf_uint8_a733.nb (MobileFaceNet 512-D)

 ── Ghi chú ──
   SQLite (residents.db) là NGUỒN DỮ LIỆU DUY NHẤT: enroll/add ghi thẳng
   vào đây, KHÔNG còn .fdb. Cabin thật chạy RTSP qua face_cabin; USB chỉ dev.
   Config vận hành (RTSP url, match_thr, cooldown, backoff...) lưu ở bảng
   cabins trong DB (schema_version 2), đọc theo --cabin-id lúc khởi động.
   Thứ tự ưu tiên CLI > DB > default: truyền cờ CLI (vd face_cabin URL, hoặc
   --match-thr) sẽ ĐÈ giá trị DB cho lần chạy đó. Đổi config trong DB cần
   khởi động lại app để áp dụng (v1 restart-to-apply, chưa hot-reload).
   Tracker duy trì ID kể cả khi người quay lưng, cache recog giảm tải NPU
   (~15 FPS). SCRFD-only (_lite) nhanh hơn nhưng mất persistence.
==============================================================
EOF
}

echo "[face] loaded shortcuts — gõ 'face_help' để xem"
