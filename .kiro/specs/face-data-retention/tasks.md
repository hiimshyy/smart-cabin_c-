# Implementation Plan: Face, thời hạn lưu và xoá dây chuyền (face-data-retention)

Yêu cầu: [requirements.md](requirements.md) · Thiết kế: [design.md](design.md)

## Tasks

- [x] 1. `src/retention_config.*` + `config/retention.json` + `tests/test_retention_config.cpp` (JSON không lệch mặc định).
- [x] 2. `src/privacy_purge.*`: RET-R2/R3, RES-R1, RES-R4, RES-R5 + `tests/test_privacy_purge.cpp` (UT-RET-1..4, UT-RES-1..4, journal/resume sau mọi bước).
- [x] 3. `src/privacy_worker.*` + `tests/test_privacy_worker.cpp`.
- [x] 4. `traffic_admin residents purge`, `privacy audit/purge/cleanup` + `tests/test_traffic_admin.sh`.
- [x] 5. `forget_resident()` trong `TripAssembler`/`TrafficLogWriter` + test.
- [x] 6. `--retention-config`, ưu tiên CLI, `env.sh` (`FACE_RETENTION_CONFIG`, mặc định tắt), `Makefile`, `tests/run_tests.sh`.
- [x] 7. `deploy/face_core`: `deleteResident()` qua `traffic_admin`, log chỉ có số + `tests/test_face_core_bridge.js`.
- [x] 8. Tích hợp `main.cpp` (kiểm tra bằng `g++ -fsyntax-only` với stub SDK; chưa build/chạy trên board).
- [ ] 9. Anh Sỹ duyệt bảng thời hạn (D1, D2) và pháp chế xác nhận thời hạn xoá.
- [ ] 10. Board: sao lưu `residents.db`/`traffic.db`, chạy `privacy cleanup` một lần (AC-RES-3), bật purge 24 h (AC-RET-1), xoá cư dân test khi app chạy (AC-RES-1/2). **Chưa có bằng chứng trên board.**
