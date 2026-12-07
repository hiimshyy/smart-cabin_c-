# Design: Face, thời hạn lưu và xoá dây chuyền (face-data-retention)

| File | Vai trò |
|---|---|
| `src/retention_config.*`, `config/retention.json` | Bảng thời hạn + loader JSON + kiểm tra miền giá trị |
| `src/privacy_purge.*` | `PrivacyPurger`: `run_retention`, `cleanup_orphans`, `purge_resident`, `resume_pending`, `audit`. Chỉ dùng SQLite C API và `std::filesystem`, không phụ thuộc OpenCV |
| `src/privacy_worker.*` | Thread hằng giờ gọi `run_retention` |
| `src/traffic_admin.cpp` | `residents purge`, `privacy audit/purge/cleanup` |
| `src/trip_assembler.*`, `src/traffic_log_writer.*` | `forget_resident()`, `scrub_resident_from_trip()` |
| `src/main.cpp` | Nạp cấu hình, ưu tiên CLI, khởi động worker, gọi `forget_resident` sau catalog reload |
| `deploy/face_core/enroll_bridge.js`, `face_core.js` | `deleteResident()` gọi `traffic_admin`, log chỉ có số |

## Quyết định thiết kế
- **Một mã nguồn cho CLI và worker.** `traffic_admin` và app dùng chung `PrivacyPurger`, nên lệnh `residents purge` cho anh Sỹ chính là bằng chứng của đường xoá tự động.
- **Journal trong `residents.db`** (bảng `pending_purges`, tạo `IF NOT EXISTS` lúc chạy, không đổi `schema.sql`/schema_version). Lý do: luôn tồn tại, cùng nơi xoá cư dân, không cần `traffic.db`.
- **S3 xoá trước cư dân, cùng giao dịch.** `match_events.resident_id` là `ON DELETE SET NULL`; xoá cư dân trước sẽ làm mất liên kết và để lại dòng không xoá được theo id.
- **Giao dịch ≤ `batch_rows` dòng**, mỗi vòng một `BEGIN IMMEDIATE`/`COMMIT`; thread-local đếm số giao dịch và số dòng lớn nhất để test chứng minh giới hạn (`PurgeReport::max_rows_per_tx`).
- **Chỉ unlink tệp nằm trong `traffic_faces/`** (`path_inside`, loại `..`), không theo symlink. Đường dẫn trong DB không đáng tin để xoá tuỳ ý.
- **DB tuỳ chọn không bao giờ bị tạo.** `traffic.db`/`people_labels.db` thiếu thì bỏ qua kho tương ứng.
- **Không log tên, căn hộ, embedding, đường dẫn ảnh.** Log và báo cáo chỉ có tên kho và số.
- **Mặc định tắt.** Số liệu thời hạn chưa được duyệt; worker cần `--retention-config`.

## Rủi ro đã biết
- `traffic_admin` và `face_core` phải triển khai cùng lúc.
- Chuyến mà `TrafficLogWriter` đã lấy ra khỏi hàng đợi ngay lúc xoá có thể vẫn ghi `resident_id` cũ; lần dọn mồ côi kế tiếp xử lý.
- Quét `face_image` tệp mất theo con trỏ nên cần vài vòng để phủ hết bảng lớn.
- `people_labels.db` do Python quản lý và có thể đang mở; chỉ xoá theo lô nhỏ với `busy_timeout`.
