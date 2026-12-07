# Implementation Plan: SOS-2 phát hiện té ngã (sos2-fall-detection)

Yêu cầu: [requirements.md](requirements.md) · Thiết kế: [design.md](design.md)

## Tasks

- [x] 1. `src/fall_config.*` + `config/fall_detection*.json` + `tests/test_fall_config.cpp`.
- [x] 2. `src/fall_detector.*` + `tests/test_fall_detector.cpp` (UT-F1..F8 và các ca: still_s 8/10/12, cửa mở, End, exit, cooldown, not_visible, burst, replay sampling, bộ nhớ, hiệu năng).
- [x] 3. `src/sos_event.h` (hàng đợi dùng chung với SOS-1).
- [x] 4. Scheduler: `set_detect_boost_interval_ms()` + test.
- [x] 5. CLI `--fall-enable/--fall-config/--fall-still-s`, `env.sh`, `Makefile`, `tests/run_tests.sh`.
- [x] 6. Tích hợp `main.cpp` (kiểm tra bằng `g++ -fsyntax-only` với stub SDK; chưa build/chạy trên board).
- [ ] 7. Ghi tên segment `.avi` vào log khi Start (FALL-R4.4): cần accessor trong `EventVideoRecorder`.
- [ ] 8. Dàn dựng + replay 5 Hz (AC-F1..F5), đo fps/nhiệt khi burst (AC-F6), tinh chỉnh ngưỡng. **Chưa có bằng chứng trên board/clip.**
- [ ] 9. Sau khi gộp nhánh SOS-1: dùng chung một `SosEventQueue` (hiện mỗi nhánh có một biến riêng: `fall_events` ở nhánh này, `sos_events` ở nhánh SOS-1).
