# Design: SOS-2 phát hiện té ngã theo chuyến đi (sos2-fall-detection)

> **ĐÃ ĐỔI theo quyết định anh Sỹ 07/12/2026 10:32** (xem requirements.md). Máy trạng thái theo từng track `None → Pending → Confirmed` của luật cũ đã bị thay bằng máy trạng thái ở mức cabin.

| File | Vai trò |
|---|---|
| `src/fall_config.*`, `config/fall_detection.json`, `config/fall_detection_replay.json` | Ngưỡng + loader JSON (`version: 2`) + kiểm tra miền giá trị. `test_fall_config` giữ JSON và mặc định không lệch nhau |
| `src/fall_detector.*` | Máy trạng thái cabin `Unknown/Running/Stopped` + bộ nhớ theo track + quyết định sau khi dừng |
| `src/sos_event.h` | `SosEvent` + `SosEventQueue` bounded drop-oldest, có `drain()` và `stats()`. **Giống hệt từng byte** bản ở nhánh SOS-1 (blob `b8a1a69`) để hai nhánh gộp được |
| `src/main.cpp` | Tạo detector; `run_fall_tick()` gọi `update()` **mỗi vòng lặp**; tín hiệu thang từ `floor_call_reg_state` (8480); `on_track_exit()` từ sự kiện EXIT của occupancy; drain `fall_events` và log thống kê |
| `src/door_inference.*` | Không đổi so với `origin/main` (đã bỏ `set_detect_boost_interval_ms`) |

## Luồng mỗi vòng lặp
1. `main` dựng `CabinSignals{valid, running}` từ thanh ghi 8480 (hợp lệ khi socket nối, đã có 8480, tuổi ≤ `signal_max_age_s`).
2. `FallDetector::update(tracks | nullptr, w, h, ts, signals)`:
   1. `step_cabin`: cập nhật `Unknown/Running/Stopped`, cộng thời gian chạy, đặt đồng hồ dừng. Khi bắt đầu chạy sau một lần đã quyết định thì xoá chuyến cũ (`reset_trip`). Khi bắt đầu chạy mà đang có cảnh báo thì `End reason=running`. Khi dừng ≥ `stop_hold_s`: chuyến hợp lệ (chạy ≥ `min_run_s`) → `post_stop_`; ngược lại bỏ.
   2. `ingest` (chỉ khi `tracks != nullptr`, đủ `min_sample_interval_ms`): mẫu thật cho id đã có bộ nhớ; id mới kế thừa bộ nhớ vắng/Lost cùng chỗ; đếm "tick không có mẫu thật" cho giai đoạn thấp; reset khi chồng box.
   3. `expire`: xoá bộ nhớ vắng quá `lost_hold_s`; kết thúc cảnh báo khi track vắng quá `end_missing_s`.
   4. `check_recovered`, `decide`.
3. `on_track_exit(id)` từ sự kiện EXIT.

## Quyết định thiết kế
- **Đồng hồ theo thời gian, không theo khung.** Lỗi cũ: `update()` chỉ chạy khi YOLO chạy, nên đồng hồ dừng khi scheduler về Idle hoặc không có khung. Nay `update()` chạy mỗi vòng, `tracks = nullptr` khi YOLO không chạy.
- **Quyết định không dùng một điểm "xác nhận".** `decide()` chạy mỗi vòng sau khi dừng đủ lâu cho tới khi có cảnh báo; điều kiện cần bằng chứng mới (mẫu thấp thật ≤ `evidence_max_age_ms` = 1000 ms). Track biến mất > 1 s trước điểm quyết định thì **không** Start (người không còn được thấy nằm ở đó); nếu họ được thấy lại, giai đoạn thấp mới bắt đầu (ngắt quãng > `low_gap_s`) và cần thêm `low_hold_s`.
- **Tuổi tín hiệu theo 8480, không theo tin nhắn bất kỳ.** `CabinStatusSignal` chỉ cập nhật thời điểm khi nhận 8480 của slave chính; thanh ghi khác không làm mới nó. Chế độ chỉ-fall có client Socket.IO riêng chỉ đăng ký thanh ghi và hạn chờ vòng lặp ≤ 500 ms để đồng hồ chạy khi mất camera.
- **Bộ nhớ chỉ giữ mẫu thật.** View Lost/predicted của id chưa có bộ nhớ bị bỏ qua. Id mới được kế thừa bộ nhớ "vắng hoặc Lost/predicted trong cùng tick" (lỗi cũ: Lost id và id mới cùng khung làm gãy handoff).
- **Chồng box không phải bất động.** IoU > `overlap_iou` đặt lại giai đoạn thấp ở mỗi tick chồng.
- **Ngồi cần baseline đứng.** Người chưa từng đứng không bị tính là ngồi (xe lăn, trẻ em). Nằm không cần baseline. Hệ quả: người ngồi sẵn từ lúc lên và không bao giờ đứng thì không bao giờ bị báo ở trạng thái ngồi.
- **Một cảnh báo cho mỗi lần dừng.** Cờ `episode_alerted_` xoá khi bắt đầu chuyến mới.
- **Tín hiệu hỏng thì không báo.** `valid=false` xoá chuyến; cảnh báo đang mở vẫn mở cho tới khi thang chạy/đứng dậy/EXIT/vắng.
- **Đã bỏ:** ứng viên rơi nhanh, đồng hồ bất động, `door_open_extra_s`, cooldown (một vị trí; QA chỉ ra lỗi), burst YOLO và `DoorInferenceScheduler::set_detect_boost_interval_ms`.

## Rủi ro đã biết
- Độ tin cậy của 8480 (`running/up/down`) chưa kiểm chứng trên board; đây là điều kiện cần của mọi cảnh báo.
- Mọi ngưỡng tư thế (`lie_ar_min`, `sit_h_ratio`) là giả thuyết chưa hiệu chỉnh trên camera cabin; ngã về phía camera, ngồi bệt, trẻ em, phản chiếu inox chưa có dữ liệu. Nếu AC-F1 < 85% hoặc AC-F3/F4 vượt ngưỡng thì chuyển sang pose model (Q1).
- Người nằm mà YOLO không thấy thì chỉ log `suspected_not_visible`.
- `stop_hold_s` 30 s so với thời gian khách thường đứng lại sau khi cửa mở là chưa đo; quét 20–60 s sau khi có dữ liệu thật.
