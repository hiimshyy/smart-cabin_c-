# Requirements: SOS-2 phát hiện té ngã từ box người (sos2-fall-detection)

Nguồn: spec SC Analyst `03_spec_SOS2_phat_hien_te_nga.md` (07/12/2026), brief SC Research (A.2–A.7), test plan SC QA (mục 8). Phạm vi W6: phát hiện té ngã → sự kiện nội bộ. **Không** gồm định dạng và gửi IoT Core. Hướng Q1 (ngoài phạm vi): pose model trên NPU A733.

Mọi ngưỡng là **đề xuất chưa được anh Sỹ chốt và chưa hiệu chỉnh trên camera cabin**. Chúng nằm trong `config/fall_detection.json` (`--fall-config`), không hard-code. `still_s` mặc định 10 s, quét 8–12 s bằng `--fall-still-s` / `FACE_FALL_STILL_S`.

## FALL-R1: Lịch sử theo track
Ring buffer `(ts, box, real)` cho mỗi track Tracked/Lost, ≤ `history_s` (8 s), ≤ `max_samples` (128) × `max_tracks` (16). Chỉ mẫu `Tracked && !predicted_only` là "thật". Track biến mất: giữ lịch sử `handoff_ms` (2000 ms); id mới trong bán kính `handoff_radius × h_ref` (0,5) kế thừa lịch sử.

## FALL-R2: Ứng viên ngã
Trong cửa sổ `fall_window_ms` (1500 ms), cả ba điều kiện, tính theo `h_ref`/`ar_ref` của chính track (trung vị mẫu "đứng", ar ≤ `ar_stand_max`, trong `[t − 4 s, t − 1 s]`, ≥ 5 mẫu):
1. `h / h_ref ≤ h_drop_ratio` (0,60).
2. `w/h ≥ max(ar_min, ar_ref × ar_gain)` (0,9; 1,6).
3. Mép trên đi xuống ≥ `top_speed` (0,8 h_ref/s) trên ≥ `fast_pairs_min` (2) cặp mẫu thật liên tiếp.
Mép dưới không đi lên quá `foot_rise_max` (0,2 h_ref). Chưa đủ baseline thì không tạo ứng viên (giới hạn đã biết: track mới chỉ có baseline sau khoảng 1,5 s đứng).

## FALL-R3: Xác nhận bằng bất động
Sau ứng viên, bất động liên tục `still_s` (10 s): tâm box lệch ≤ `still_move_max × h_ref` (0,15) so với trung vị, `h ≤ 0,75 h_ref`. Lệch hoặc cao hơn thì đồng hồ bất động bắt đầu lại. `h ≥ 0,85 h_ref` trước khi xác nhận → huỷ (`reason=recovered`). Tỉ lệ mẫu thật trong khoảng đó ≥ 50%; thấp hơn thì chỉ log `suspected_not_visible`, **không** cảnh báo (D4, P2).

**Giữ ứng viên khi track Lost (brief W6):** ứng viên và lịch sử sống thêm `still_s + lost_hold_extra_s` (5 s) sau khi track Lost/mất; id mới cùng chỗ kế thừa. Mỗi lần chạy mà track vắng được tính là một mẫu không nhìn thấy.

## FALL-R4: Sự kiện
1. Xác nhận: `LOG_WARN("fall", "confirmed track=%d cabin=%d still_ms=%d h_ratio=%.2f ar=%.2f")` và `SosEvent{Fall, Start, cabin_id, track_id, ts_ms}`.
2. `End` khi `h ≥ 0,85 h_ref` liên tục `recover_hold_s` (2 s), khi track rời qua cửa (`OccupancyEvent::Exit`), hoặc khi track vắng `end_missing_s` (60 s).
3. Mỗi track một sự kiện mở. Cooldown `cooldown_s` (30 s) cho cùng vị trí (`cooldown_radius` × h_ref).
4. Không lưu ảnh. Log `start ... recording=<0|1>`. **Chưa làm** ghi tên segment `.avi`: `EventVideoRecorder` không có accessor tên segment; thêm accessor là việc riêng.

## FALL-R5: Chống báo nhầm
1. `DoorOpen` không chặn phát hiện nhưng cộng `door_open_extra_s` (5 s) vào thời gian bất động.
2. Hai box chồng nhau IoU > `overlap_iou` (0,5) trong lúc ứng viên: `ambiguous`, không xác nhận cho tới khi tách ra.
3. Box chạm mép trên/dưới khung (≤ `edge_margin` 2%): không tạo ứng viên.

## FALL-R6: Cấu hình, hiệu năng
1. `--fall-enable 0|1`, `--fall-config PATH`, `--fall-still-s F`; `env.sh`: `FACE_FALL_CONFIG`, `FACE_FALL_ENABLE`, `FACE_FALL_STILL_S`. Áp dụng sau restart.
2. Analyzer thuần, đồng bộ, chạy sau `track_views`, chỉ trên frame có `run_person`; không I/O. Đo trên x86 ≈ 30 µs/frame với 6 track; **chưa có bằng chứng trên A55** (mục tiêu ≤ 0,5 ms).
3. `min_sample_interval_ms` (0 mặc định; replay dùng `config/fall_detection_replay.json` = 200).

## Tăng tần suất detect khi nghi rơi (brief W6, Research A.4.1)
Khi trong cửa sổ `fall_window_ms` chiều cao box giảm ≥ `burst_hr_drop` (0,25 h_ref) hoặc mép trên đi xuống ≥ `burst_top_speed` (0,4 h_ref/s), hoặc khi tạo ứng viên: `FallDetector::wants_fast_detect()` đúng trong `burst_hold_ms` (3000 ms); `DoorInferenceScheduler::set_detect_boost_interval_ms()` nâng YOLO lên 1 lần / `burst_interval_ms` (66,7 ms ≈ 15 Hz) ở `Occupied`/`EmptyGrace`/`Degraded`. Tư thế thấp ổn định không giữ burst. `burst_hold_ms = 0` tắt. **Chi phí nhiệt/FPS: chưa có bằng chứng trên board** (ngưỡng dừng 85 °C).

## Chưa có bằng chứng
AC-F1..F6 (dàn dựng, replay, soak, hiệu năng) chưa chạy: không có clip dàn dựng và board hiện không vào được. Toàn bộ ngưỡng là giả thuyết.
