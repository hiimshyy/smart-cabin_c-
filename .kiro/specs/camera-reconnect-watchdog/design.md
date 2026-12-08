# Thiết kế Dự phòng — `camera-reconnect-watchdog` *(Chờ triển khai sau)*

> **Trạng thái**: Ghi nhận thiết kế (chưa triển khai). Tạo ngày `2026-12-08` để theo dõi và triển khai sau khi cần gia cố khả năng tự hồi phục RTSP khi mất mạng im lặng.

---

## 1. Hiện trạng Xử lý Mất Kết nối Camera

- **Luồng đọc video** ([video_io.cpp](file:///home/orangepi/face_recog_app/src/video_io.cpp#L61-L126)):
  - Khi `cap->read()` lỗi liên tiếp `fail_reopen_threshold = 30` lần (mỗi lần nghỉ `5 ms`), `capture_worker` đóng handle cũ và tự kết nối lại theo exponential backoff (`reconnect_min_ms = 500 ms` → `reconnect_max_ms = 10 000 ms`).
  - Ở chế độ RTSP, nếu camera chưa online lúc khởi động ([main.cpp](file:///home/orangepi/face_recog_app/src/main.cpp#L275-L289)), app không thoát mà để `capture_worker` tự retry.
  - Vòng lặp chính dùng `wait_for_frame_or_deadline(...)` nên trong lúc mất hình:
    - Hot-reload `db/residents.db`, Socket.IO, và `traffic.db` vẫn tiếp tục chạy.
    - `OccupancyCounter` chuyển sang trạng thái `Uncertain` (không đếm sai về `0`).
    - Nhận diện & gọi tầng tự động tạm dừng (không gọi nhầm).

## 2. Điểm yếu Cần Gia cố (Half-Open TCP / Silent Drop)

- Pipeline GStreamer ở [video_io.cpp](file:///home/orangepi/face_recog_app/src/video_io.cpp#L164-L173) đang dùng `uridecodebin` mặc định, chưa đặt `tcp-timeout` ngắn cho `rtspsrc` và chưa có watchdog phát hiện `cap->read()` bị block kéo dài.
- Nếu camera bị **rút dây mạng đột ngột / mất điện switch** (không có gói TCP RST), `cap->read()` có thể chờ hết timeout mặc định của GStreamer/TCP (**~20–60 giây**) mới trả `false` để bắt đầu vòng reconnect.

## 3. Phương án Triển khai Khi Kích hoạt

1. **Giới hạn timeout ngay trong pipeline GStreamer (`build_gst_pipeline`)**:
   - Chuyển nhánh `rtsp://` từ `uridecodebin` sang `rtspsrc location=<url> latency=<ms> tcp-timeout=5000000 retry=3 ! decodebin ! ...` (timeout `5s`, tự động báo EOS/lỗi khi mất gói im lặng), giữ `uridecodebin` cho `http://` / `file://`.
2. **Capture-frame Watchdog (tùy chọn bổ sung)**:
   - Theo dõi `last_frame_ms` (atomic) từ `capture_worker`; nếu quá ngưỡng (vd `15s` không nhận được frame mới trong khi `cap->read()` đang block), ghi log `WARN [cam] capture stalled > 15s` và đánh dấu trạng thái `camera_offline` lên `system_metrics` / cảnh báo vận hành.
3. **Kiểm thử**:
   - Unit test `build_gst_pipeline` cho `rtsp://` vs `file://` và test mô phỏng stall không làm kẹt `SIGTERM` shutdown.
