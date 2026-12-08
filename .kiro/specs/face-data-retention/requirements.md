# Requirements: Face, thời hạn lưu và xoá dây chuyền (face-data-retention)

Nguồn: spec SC Analyst `04_spec_Face_thoi_han_luu_va_xoa_day_chuyen.md` (07/12/2026). Tài liệu này ghi **phần đã code** và **phần chưa làm hoặc chưa có bằng chứng**. Căn cứ pháp lý nằm trong spec gốc; các thời hạn là mục tiêu kỹ thuật **chưa được anh Sỹ duyệt và pháp chế chưa xác nhận** (D1, D2).

Bảng thời hạn nằm trong `config/retention.json` (`--retention-config`), không hard-code. **Worker xoá định kỳ mới (`PrivacyPurgeWorker`) chỉ chạy khi có `--retention-config`** (`env.sh`: `FACE_RETENTION_CONFIG`, mặc định rỗng). **Không có nghĩa là app không xoá gì:** purge cũ của `TrafficLogWriter` (chuyến 730 ngày, visitor 90 ngày, ảnh mặt 30 ngày, trần ảnh mặt 5 GB) vẫn chạy mỗi giờ khi bật traffic, theo `--traffic-retention-days`, `--visitor-retention-days`, `--face-retention-days`. Khởi động ghi một dòng log `legacy purge ...` với các giá trị đang áp dụng. Giữ nguyên mặc định này theo yêu cầu; chờ anh Sỹ quyết.

## RET-R1: Bảng thời hạn lưu
`config/retention.json`, `0` = không áp dụng. Mặc định = bảng mục 4 của spec 04:

| Khóa | Kho | Mặc định |
|---|---|---:|
| `match_events_days` | S3 dòng `match_events` | 30 |
| `match_event_snapshot_days` | S3 cột `snapshot` | 7 |
| `trip_face_image_days` | S7 ảnh mặt theo chuyến + cột `face_image` | 30 |
| `trip_embedding_days` | S8 `passenger_trips.face_embedding` | 90 |
| `trip_days` | S9 dòng chuyến (cờ `--traffic-retention-days`) | 730 |
| `visitor_embedding_days` | S10 (cờ `--visitor-retention-days`) | 90 |
| `audit_days` | S11 `admin_audit` | 730 |
| `record_video_days` | S12 video `--record-dir` | 7 |
| `animal_snapshot_days` | S13 ảnh thú | 30 |
| `inactive_resident_days` | RET-R3 `active=0` | 30 |
| `stale_resident_days` | RET-R3 chỉ báo cáo | 365 |

CLI thắng JSON: `--traffic-retention-days`, `--visitor-retention-days`, `--face-retention-days` truyền tay thì giữ giá trị CLI (`AppConfig::passed`). Áp dụng sau restart.

## RET-R2: Dọn định kỳ không chặn vòng frame
`PrivacyPurgeWorker` (thread riêng, mặc định mỗi 3600 s, trễ 60 s sau khi khởi động). Mỗi giao dịch ghi ≤ `batch_rows` (500) dòng, chờ `SQLITE_BUSY` 5 s. Phạm vi: S3 (xoá dòng, NULL snapshot), S7 (xoá tệp quá hạn + NULL `face_image`, và NULL `face_image` khi tệp đã biến mất, quét tối đa `face_scan_rows` dòng/lần theo con trỏ rowid), S8 (NULL embedding, giữ dòng chuyến), S10 (xoá `visitors` trạng thái `expired|deleted|merged` không còn chuyến), S11, S12, S13 (theo mtime, rồi xoá thư mục rỗng), S15 (dòng mồ côi). Mỗi lần chạy log `privacy purge store=<S#> deleted=<n> nulled=<n> files=<n> ms=<t>`, chỉ có số.

## RET-R3: Cư dân không còn hoạt động
`active = 0` quá `inactive_resident_days` → xoá như RES-R1. Không nhận diện quá `stale_resident_days` → chỉ ghi id số vào `stale_residents.txt` (D3), không xoá.

## RES-R1: Xoá cư dân kéo theo dữ liệu liên quan
`traffic_admin residents purge (<id> | --ext-id X) [--yes] [--json]`. Idempotent, có journal `pending_purges` trong `residents.db`. Thứ tự:
1. Journal. 2. **Bước 1 (một giao dịch):** xoá `match_events` của cư dân, rồi `residents` (cascade `embeddings`), để app ngừng nhận diện qua hot reload. (S3 phải xoá *trước* cư dân, vì `ON DELETE SET NULL` sẽ làm mất liên kết.) 3. Bước 2: S4 thư mục chân dung. 4. Bước 3: `traffic.db`: xoá ảnh S7 của cư dân (chỉ tệp nằm trong `traffic_faces/`), rồi `face_embedding=NULL`, `face_image=NULL`, `identity_kind='unidentified'`, `resident_id=NULL` cho chuyến; `suggested_resident_*=NULL`; `visitors.promoted_resident_id=NULL`; `admin_audit.resident_id=NULL` và thêm một dòng `resident_purged` (id nằm trong `detail`, cột `resident_id` NULL); thống kê chuyến giữ lại (D5). 5. Bước 4: S15 (`people.linked_resident_id`, `dismissed_resident_matches`). 6. Xoá dòng journal.
Dừng giữa chừng thì lần sau (hoặc worker hằng giờ) làm tiếp. Tên kho in ra chỉ có số. Không bao giờ tạo `traffic.db` mới.

## RES-R2: Đường xoá từ face_core
`deploy/face_core/enroll_bridge.js`: `deleteResident()` gọi `traffic_admin residents purge ... --yes --json` (mảng argv, `ext_id` chỉ `[A-Za-z0-9_-]`), thay cho `DELETE FROM residents` trực tiếp; `RESIDENT_PURGE_LEGACY=1` giữ đường cũ. Giữ thứ tự: xoá edge thành công thì mới xoá Mongo và thư mục ảnh (S5). Ba dòng `console.log` có tên và đường dẫn đã chỉ còn `id=` và số. **Triển khai `deploy/face_core/` lên `/edge/face_core/` và binary `traffic_admin` là việc của anh Sỹ** (hai việc phải đi cùng nhau, nếu không xoá cư dân sẽ báo lỗi `purge_error`).

## RES-R3: Hiệu lực khi app đang chạy
Hot reload mỗi 1000 ms đã có sẵn (xoá danh tính track). Thêm: khi catalog reload báo cư dân bị xoá, `TripAssembler::forget_resident()` và `TrafficLogWriter::forget_resident()` gỡ danh tính, embedding, ảnh crop khỏi chuyến đang mở/đang chờ ghi. Chuyến worker đã lấy khỏi hàng đợi thì do lần dọn mồ côi kế tiếp xử lý (tối đa 1 giờ). **Chưa đo ≤ 2 s trên board** (AC-RES-1).

## RES-R4: Dọn phần sót
`privacy cleanup` (một lần, hỏi xác nhận sao lưu) và mỗi lần chạy hằng giờ: thư mục chân dung và tệp `emb_<id>.png` mồ côi, chuyến/visitor/audit nêu cư dân không còn tồn tại, `match_events` mồ côi, dòng people-ui trỏ visitor/trip/tệp/cư dân không còn. D4: `match_events` mồ côi chỉ tính `action IN ('matched','floor_changed','override')`, vì `unknown`/`error`/`cancelled` hợp lệ có `resident_id` NULL.

## RES-R5: Kiểm tra sót dữ liệu
`traffic_admin privacy audit [--resident-id N] [--strict] [--json]`. Chỉ đọc, chỉ số. `--strict` trả exit 3 nếu còn tham chiếu. Chế độ toàn cục đếm quá hạn và mồ côi.

## Sửa theo review QA 07/12 (commit sửa lỗi)
- **Symlink:** `safe_unlink()` chỉ xoá tệp thường (không phải symlink) có thư mục cha *thật* (đã resolve symlink) nằm trong `traffic_faces/` thật; ngoài ra từ chối. Áp dụng cho xoá cư dân, aging S7 và quét sau xoá.
- **Lỗi bị nuốt:** unlink hỏng hoặc bị từ chối thì **giữ nguyên `face_image` và danh tính chuyến**, báo `report.ok=false`, bước chưa đánh dấu xong (journal còn) để thử lại; audit vẫn thấy tham chiếu. `remove_all` thư mục chân dung, tệp video/ảnh quá hạn, tệp chân dung mồ côi cũng báo lỗi. Lỗi ghi/cập nhật/xoá `pending_purges` được kiểm tra: lỗi ghi journal huỷ cả lệnh **trước khi** xoá gì.
- **Giao dịch cascade:** `match_events` của cư dân xoá theo lô ≤ `batch_rows`, dòng `residents` xoá sau cùng trong giao dịch chỉ chạy khi không còn event nào (event mới ghi trong lúc xoá không bị mồ côi).
- **Race ghi lại dữ liệu:** `TrafficLogWriter::forget_resident()` nhớ id đã xoá; mọi chuyến của tiến trình này, kể cả chuyến worker đã lấy khỏi hàng đợi, bị gỡ danh tính/embedding/ảnh ngay trước khi ghi; một mục `ScrubResident` xếp ngay sau đó quét `traffic.db` (`scrub_resident_in_traffic_db`) cho các chuyến đã ghi trước khi app nhận ra. Không phụ thuộc worker retention.
- **"Mặc định tắt":** chỉ **worker mới** (`PrivacyPurgeWorker`) là opt-in. Purge cũ trong `TrafficLogWriter` (730/90/30 ngày) có từ trước và **vẫn chạy như cũ** khi không có `--retention-config`; khi có JSON, ba kỳ hạn đó theo JSON và **0 nghĩa là không áp dụng** (`purge_expired(…, 0, …)` và `prune_face_files` không xoá theo tuổi). Chờ anh Sỹ quyết có tắt hẳn purge cũ hay không.

## Chưa làm / chưa có bằng chứng
- S5 Mongo và thư mục ảnh đăng ký: thuộc `face_core.js` (đã giữ thứ tự), chưa chạy với Mongo thật.
- S6 thư mục `faces/` trong repo, S14 log (đã có 14 ngày), S16 log PM2: ngoài code C++; chưa kiểm tra PM2 trên board.
- Mã hoá dữ liệu lúc lưu, bằng chứng đồng ý (`consent_at`), DPIA: ngoài phạm vi.
- AC-RES-1/2/3 và AC-RET-1 trên board: **chưa có bằng chứng** (board chỉ đọc, hiện không vào được).

- **Journal xoá dở và resident khác dùng lại cùng id (QA vòng 5):** `resume_pending()` (worker retention gọi mỗi giờ, và `privacy purge`/`cleanup`) chỉ resume một journal `(id, ext-id)` khi resident hiện có ở `id` đó có đúng `ext-id` của journal, hoặc không còn resident nào ở `id`. Nếu `id` đã thuộc resident khác (ext-id khác) thì **không chạy bước nào** (mọi bước xoá theo id số nên sẽ xoá nhầm người đó): journal được giữ, log WARN và đếm ở `J.conflicted_journals`; không công cụ nào hoàn tất journal Conflict (xem QA vòng 7 và 8 bên dưới). `residents.id` là AUTOINCREMENT nên tình huống này chỉ xảy ra khi bảng bị sửa tay hoặc khôi phục từ bản sao lưu.
- **Trạng thái journal và mọi đường theo id số (QA vòng 6):** một journal xoá dở được xếp loại so với bảng `residents`: *Verified* (journal có ext-id và id còn trống hoặc vẫn là resident đó), *Unverified* (journal **không có ext-id**: cũ hoặc resident không có ext-id), *Conflict* (id giờ thuộc resident có ext-id khác), *Error* (không trả lời được vì lỗi SQLite). Mọi đường **tự động** theo id số chỉ chạy với Verified: `resume_pending()` không chạy gì cho Unverified/Conflict/Error (giữ journal, WARN, đếm `J.unverified_journals` / `J.conflicted_journals`; Error làm pass fail, xem QA vòng 8), và quét resident không hoạt động (RET-R3) **bỏ qua** id có journal Conflict/Unverified (đếm `J.skipped_inactive`) ở cùng pass lẫn các pass sau. `purge_resident` theo số hoặc theo ext-id từ chối khi journal Conflict/Error; với Unverified thì cho phép (người vận hành gọi tên id bằng tay là cách duy nhất để xong); cặp id + ext-id tường minh còn phải trùng ext-id của journal đang có cho id đó. Khi đang chạy bước 1, ext-id của resident được kiểm lại mỗi vòng và trong chính transaction xoá dòng resident: nếu đổi người thì dừng, không xoá.
- **Xoá tay, kiểm tra trong transaction và lỗi đọc danh tính (QA vòng 7, thay thế phần "cặp id + ext-id khớp journal vẫn resume" của vòng 4):**
  1. **Journal Conflict** (id giờ thuộc resident có ext-id khác) **không bao giờ** được hoàn tất bằng tay: xoá theo số, theo ext-id hay theo đúng cặp của journal đều bị từ chối, vì mọi bước khoá theo id số và sẽ xoá người đó. Journal giữ nguyên và **không được xoá bằng SQL**: nó chờ một quy trình xử lý có sao lưu trước và ghi vết (audit trail). Quy trình đó **chưa được xây**; chỉ là đề xuất để anh Sỹ duyệt ở lượt sau (xem mục "Điểm còn mở" bên dưới).
  2. **Journal Unverified** (không có ext-id) chỉ được hoàn tất bằng tay khi người vận hành truyền cờ xác nhận tường minh (`ResidentRef::confirm_unverified`, CLI `traffic_admin residents purge <id> --confirm-unverified`) **và** không còn resident nào mang id đó. Thiếu cờ, hoặc còn resident ở id đó, thì từ chối. Hệ quả đã biết: resident không có ext-id mà purge dở ở bước 0 sẽ không tự xong được; nó chỉ xong bằng đường `--confirm-unverified` ở trên, không bằng cách xoá dòng journal bằng SQL.
  3. **Bước 1 kiểm lại danh tính bên trong transaction của từng lô** (`run_batched(..., guard)` chạy ngay sau `BEGIN IMMEDIATE`, khi đã giữ khoá ghi): ext-id của resident lệch (kể cả resident không ext-id mà dòng nay có ext-id) thì rollback lô đó và dừng, không xoá event/embedding của người mới. Dòng resident cũng chỉ bị xoá khi còn đúng ext-id trong chính transaction xoá.
  4. **Mọi lỗi SQLite khi đọc danh tính là fail-closed:** tra id theo ext-id, đọc ext-id của resident, đọc journal đều có ba đáp án (có dòng / không có / lỗi) và lỗi bị từ chối kèm báo lỗi, không còn bị đọc thành "không có ai". `cleanup_orphans` dừng (không xoá gì) khi không đọc được bảng `residents`, `embeddings`, danh tính trong `traffic.db`, hoặc `visitors`/`passenger_trips` cho nhãn people (người dùng nhãn people bị bỏ qua và báo lỗi); các bảng people đọc dở thì không xoá. Quét resident không hoạt động báo lỗi nếu không đọc được. `privacy audit` coi một số đếm không đọc được là lỗi chứ không phải 0.
- **Lỗi đọc dữ liệu làm dừng cả lượt (QA vòng 8):** bốn chỗ còn coi lỗi đọc như "không có gì" đã được sửa, mỗi chỗ có test giả lập lỗi đọc (`tests/test_privacy_purge.cpp`, các test `QA round 8`):
  1. `resume_pending()` đọc cả danh sách journal trước khi chạy; nếu chỉ đọc được một phần (`sqlite3_step` lỗi giữa chừng) thì **không resume entry nào** và trả lỗi. Một entry mà `journal_state` không trả lời được (Error) cũng dừng cả lượt, không chuyển sang entry sau. `run_retention` dừng ngay sau đó, không chạy luật theo tuổi.
  2. Quét resident không hoạt động (RET-R3) phân loại **mọi** ứng viên trước khi xoá ai. Journal Conflict/Unverified vẫn bị bỏ qua (`J.skipped_inactive`); journal **không đọc được** (Error) làm huỷ cả lượt quét và báo lỗi, không resident nào bị xoá trong lượt đó.
  3. `cleanup_orphans` mở `traffic.db` và `people_labels.db` **trước khi xoá bất cứ thứ gì**. File đã tồn tại mà không mở được là lỗi của cả lượt (`people_labels open` / `traffic open`), không phải kho để bỏ qua; không xoá gì.
  4. Hàm kiểm tra bảng có ba đáp án (`Conn::has_table`: có / không có / lỗi đọc). Chỉ bảng thực sự không có mới bị bỏ qua; lỗi đọc làm purge không ghi bước là xong (journal giữ ở bước cũ để thử lại), `cleanup_orphans` báo lỗi và không xoá, `privacy audit` báo số đếm không đọc được thay vì 0.
- **Lỗi ghi không bị nuốt (QA vòng 9):** hai đường còn báo thành công khi một câu lệnh ghi thất bại đã được sửa, mỗi đường có test giả lập lỗi và ca đối chứng (`test_face_scan_errors_fail_the_pass`, `test_people_cleanup_write_errors_are_reported`).
  1. **Quét tồn tại ảnh S7** (`face_image` trỏ tới tệp đã mất): lỗi prepare, đọc dở (`sqlite3_step` lỗi), `BEGIN`, `UPDATE` hoặc `COMMIT` đều làm pass thất bại (`face image existence scan`). Mỗi giao dịch ≤ `batch_rows` dòng; `nulled` chỉ tăng sau `COMMIT` thành công; con trỏ quét chỉ nhích khi cả lượt quét và ghi thành công, nên pass lỗi được thử lại đúng những dòng đó.
  2. **Dọn nhãn people mồ côi (S15):** mỗi lô xoá chạy trong một giao dịch có kiểm mọi mã trả về (`in_transaction`: `BEGIN`, từng `DELETE`, `COMMIT`; lỗi thì `ROLLBACK`). `deleted` chỉ tăng sau `COMMIT` thành công; lỗi được báo (pass thất bại) và dòng ở lại cho pass sau. Lệnh xoá cluster rỗng cũng được kiểm kết quả.
- **Rà soát một lượt mọi lệnh SQLite và thao tác file (QA vòng 10):** bảng từng dòng, loại lệnh và trạng thái nằm ở `error-propagation-audit.md` (cùng thư mục). Sửa ở vòng này: `remove_face_images()` kiểm mã cuối của SELECT và dùng giao dịch có kiểm (`nulled` tăng sau COMMIT); báo cáo D3 fail khi prepare/đọc/ghi lỗi và ghi qua file tạm rồi đổi tên; COMMIT của giao dịch chỉ đọc được kiểm; mọi `bind` được kiểm mã; "có file/thư mục không" có ba đáp án (`file_state`, `dir_state`), "không biết" là lỗi; `purge_old_files`, dọn chân dung mồ côi và `audit` không bỏ qua thư mục không đọc được. Test giả lập lỗi: `test_remove_face_images_fails_closed`, `test_stale_report_errors_fail_the_pass`, `test_unexaminable_paths_fail_closed`, `test_failed_bind_is_an_error`.
- **Điểm còn mở (chờ anh Sỹ duyệt, không làm trong lượt này):** quy trình xử lý journal Conflict có sao lưu `residents.db` trước và ghi vết (ai, khi nào, id, ext-id của journal và của resident hiện tại). Đến khi có quy trình này, journal Conflict ở nguyên trạng và **không xoá bằng SQL**. Chưa có lệnh quản trị mới nào cho việc này.
