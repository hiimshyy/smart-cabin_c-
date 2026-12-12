# Implementation Plan: SOS-2 phát hiện té ngã theo chuyến đi (sos2-fall-detection)

Yêu cầu: [requirements.md](requirements.md) · Thiết kế: [design.md](design.md)

> Đã đổi theo quyết định anh Sỹ 07/12/2026 10:32 (định nghĩa theo chuyến đi). Các task của luật cũ (rơi nhanh/bất động/cooldown/burst) đã bị thay.

## Tasks

- [x] 1. `src/fall_config.*` + `config/fall_detection*.json` (version 2) + `tests/test_fall_config.cpp` (quét `stop_hold_s` 20/30/45/60, từ chối version 1).
- [x] 2. `src/fall_detector.*` + `tests/test_fall_detector.cpp`: chỉ báo sau chuyến + dừng ≥ `stop_hold_s`, không báo giữa chuyến, đứng thì chỉ log, ngồi cần baseline, không tín hiệu thì không báo, đồng hồ chạy khi `tracks = nullptr`, handoff cùng khung, chồng box, bằng chứng mới, 4 lý do End, một cảnh báo mỗi lần dừng, bộ nhớ có giới hạn, replay, hiệu năng, hàng đợi có `drain()`/`stats()`.
- [x] 3. `src/sos_event.h` giống từng byte bản SOS-1 (có `drain()`, `stats()`).
- [x] 4. Bỏ `set_detect_boost_interval_ms` khỏi `door_inference.*` (bằng `origin/main`).
- [x] 5. CLI `--fall-enable/--fall-config/--fall-stop-hold-s`, `env.sh` (`FACE_FALL_STOP_HOLD_S`), `Makefile`, `tests/run_tests.sh`.
- [x] 6. Tích hợp `main.cpp`: tín hiệu 8480, `run_fall_tick()` mỗi vòng, drain + log hàng đợi (kiểm tra bằng `g++ -fsyntax-only` với stub SDK; chưa build/chạy trên board).
- [x] 6b. QA tái kiểm 07/12: tuổi tín hiệu theo 8480 riêng (`src/cabin_signal.*`, `tests/test_cabin_signal.cpp`); client Socket.IO chỉ-thanh-ghi cho chế độ chỉ-fall; hạn chờ vòng lặp cho fall; `onboard_ms` chỉ cộng phần trong đoạn chạy hiện tại; `evidence_max_age_ms` 3000 → 1000 và không Start khi bằng chứng cũ; hồi phục cần mẫu đứng liên tục còn mới.
- [x] 6c. QA vòng 3 (07/12): Start chỉ khi mẫu thật mới nhất là nằm/ngồi; thời gian không có khung không tính vào hồi phục (`recover_max_gap_ms`); giá trị 8480 gắn với phiên Socket.IO (gói phiên cũ bị bỏ, kết nối lại thì hết hiệu lực).
- [ ] 7. Ghi tên segment `.avi` vào log khi Start (FALL-R4.4): cần accessor trong `EventVideoRecorder`.
- [ ] 8. Kiểm chứng 8480 `running/up/down` và thời điểm dừng trên board thật; dàn dựng + replay (AC-F1..F5); đo fps/nhiệt (AC-F6); chỉnh `stop_hold_s` 20–60 s và ngưỡng tư thế. **Chưa có bằng chứng trên board/clip.**
- [ ] 9. Sau khi gộp nhánh SOS-1: dùng chung một `SosEventQueue` (`sos_events` — đã gộp khi merge `ddca929`, mặc định `enable: 0` cho đến khi kiểm chứng trên board) và một consumer thật gửi IoT Core (chưa làm).
- [ ] 10. Chờ anh Sỹ: người ngồi xuống sau khi thang đã dừng quá `stop_hold_s` có bị báo không (hiện: có, nếu đã ở trong chuyến).
