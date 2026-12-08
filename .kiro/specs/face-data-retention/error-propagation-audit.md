# Bảng rà soát lan truyền lỗi trong `src/privacy_purge.cpp` (QA vòng 10)

Phạm vi: **mọi** lệnh `sqlite3_prepare/bind/step/exec/open`, `BEGIN/COMMIT/ROLLBACK`, và mọi thao tác ghi, xoá, liệt kê file trong `src/privacy_purge.cpp`. Số dòng là của file đó ở commit chứa tài liệu này (file này nằm riêng nên không làm lệch số dòng).

Quy ước trạng thái:

- **OK**: đã kiểm kết quả và lan truyền lỗi từ trước vòng 10.
- **SỬA r8 / r9 / r10**: sai (nuốt lỗi hoặc đếm trước COMMIT) và đã sửa ở vòng đó.
- **Không cần**: có lý do ghi ngay trong dòng.

Quy tắc chung sau vòng 10:

1. Mọi `bind` trả mã SQLite và được kiểm (`Binder` trả `int`, `binds_ok({...})`). Một tham số bind lỗi là NULL, và `WHERE x = NULL` khớp 0 dòng, đọc như "không có gì".
2. Mọi lần đọc danh sách kiểm mã cuối là `SQLITE_DONE`, không chỉ `== SQLITE_ROW`.
3. Mọi giao dịch ghi đi qua `run_batched` hoặc `in_transaction` (BEGIN, thân, COMMIT, ROLLBACK khi lỗi). Bộ đếm `nulled/deleted` chỉ tăng sau COMMIT thành công. `files` đếm lúc `unlink` xong vì là sự thật trên đĩa.
4. "Có file/bảng không" có ba đáp án (có / không / không biết). "Không biết" luôn là lỗi, không phải "không có": `has_table`, `file_state`, `db_present`, `dir_state`.

## A. Hàm dùng chung (dòng 35-430)

| Dòng | Lệnh | Trạng thái |
|---|---|---|
| 35, 44, 64 | `sqlite3_close` | Không cần: đóng ở destructor hoặc đường lỗi; mọi `Stmt` là RAII nên không có statement chưa finalize; kết quả không đổi quyết định nào. |
| 41 | `sqlite3_open_v2` | OK: lỗi trả false. |
| 51 | `PRAGMA foreign_keys=ON` | Không cần kiểm trực tiếp: đọc lại ở dòng 57-61 (`PRAGMA foreign_keys;`), khác 1 thì `open` thất bại (fail-closed). |
| 57-61 | prepare/step/finalize của probe | OK. |
| 75 | `Conn::exec` | OK: trả bool và thông điệp lỗi. |
| 90-109 | `has_table` prepare / bind / step | SỬA r8 (ba đáp án có/không/lỗi) và SỬA r10 (bind). |
| 121, 127 | `Stmt` finalize / prepare | prepare trả bool (OK); finalize ở destructor: Không cần. |
| 150 | `binds_ok` | SỬA r10 (mới): kiểm mọi mã bind. |
| 177-222 | `run_batched` | BEGIN 185 OK; prepare 193 OK; bind 199 SỬA r10; step 205 OK; COMMIT 212 OK; ROLLBACK 188/196/202/208/214 chạy sau khi lỗi gốc đã được ghi, kết quả bỏ qua có chủ đích (không che lỗi gốc, SỬA r10: trước đó ROLLBACK ghi đè `error`). `changed_total` tăng sau COMMIT: OK. |
| 228-241 | `in_transaction` | SỬA r9 (mới): BEGIN, thân, COMMIT, ROLLBACK khi lỗi. |
| 244-250 | `scalar_int` | OK: chỉ dùng cho `COUNT(*)` (luôn có đúng một dòng), nên "không phải ROW" là lỗi. Bind SỬA r10. |
| 257-266 | `query_int` | OK/SỬA r8: ba đáp án Row/None/Error. Bind SỬA r10. |
| 269, 273 | `bind_int64`, `bind_text` | SỬA r10: trả mã SQLite. |
| 289-303 | `file_state`, `db_present` | SỬA r10: thay `access()`; EACCES, ELOOP, EIO là "không biết" và làm bước thất bại. |
| 313-330 | `safe_unlink` (`lstat` 316, `unlink` 329) | OK: ENOENT là Missing; mọi lỗi khác là Failed hoặc Refused và được người gọi đếm (`unremovable`). |
| 345-402 | `purge_old_files` (stat 350, directory_iterator 362, lstat 369, unlink 383, rmdir 395) | SỬA r10: bỏ `skip_permission_denied` (nuốt thư mục không đọc được); thư mục không liệt kê được, `lstat` lỗi, danh sách dừng giữa chừng, `rmdir` lỗi khác ENOTEMPTY đều tính vào `failed`. |
| 406-423 | `dir_state`, `count_tree` | SỬA r10 (mới): thay `fs::is_directory(ec)` bỏ qua `ec`. |

## B. Journal và `traffic.db` (dòng 475-710)

| Dòng | Lệnh | Trạng thái |
|---|---|---|
| 475-480 | `ensure_journal` (`CREATE TABLE IF NOT EXISTS`) | OK. |
| 498 | prepare SELECT ảnh | OK. |
| 503-504 | bind cursor / batch | SỬA r10. |
| 509-523 | vòng step đọc danh sách ảnh | SỬA r10 (blocker 1): mã cuối khác `SQLITE_DONE` thì trả lỗi, không unlink, không UPDATE. Trước đó `rows.empty()` trả true khi lỗi ở dòng đầu. |
| 529-563 | giao dịch ghi (unlink + UPDATE) | SỬA r10: dùng `in_transaction`; trước đó COMMIT lỗi trả false nhưng giao dịch còn mở. UPDATE prepare 540 / bind 545 / step 550 đều kiểm. `nulled` tăng sau COMMIT (SỬA r10, trước đó tăng trước). |
| 533 | `safe_unlink` | OK: Refused/Failed đếm `unremovable` và giữ tham chiếu. |
| 588, 600, 611, 620 | `run_batched` (trips, suggested, visitors, audit) | OK. |
| 631-643 | INSERT audit: prepare OK, bind SỬA r10, step OK | OK / SỬA r10. |
| 658-659 | `has_table` | SỬA r8. |
| 665, 674 | `run_batched` people / dismissed | OK. `deleted` cộng cả khi lỗi giữa chừng để phần đã COMMIT được báo (SỬA r10). |
| 689-709 | `id_set`, `text_set` | OK: trả `rc == SQLITE_DONE`. |

## C. `journal_state` và `run_resident_steps` (dòng 770-1015)

| Dòng | Lệnh | Trạng thái |
|---|---|---|
| 774-778, 787-789 | `journal_state` prepare / bind / step | OK (Error); bind SỬA r10. |
| 811-813 | `same_resident` | OK (lỗi nghĩa là không chắc, trả false); bind SỬA r10. |
| 822-829 | `mark` (UPDATE step) | OK; bind SỬA r10; `finish_step` biến lỗi thành `fail`. |
| 868, 872 | `run_batched` events / embeddings | OK. |
| 876 | `BEGIN IMMEDIATE` | OK. |
| 878, 880 | `scalar_int` đếm còn lại | OK; thông điệp lỗi lấy trước ROLLBACK (SỬA r10). |
| 884, 890 | ROLLBACK | Không cần kiểm (đang trả lỗi gốc). |
| 895 | `COMMIT` của giao dịch chỉ đọc (nhánh `left > 0`) | SỬA r10 (mục 3 của QA): kiểm kết quả, ROLLBACK và `fail` khi lỗi. |
| 903, 909, 914 | DELETE residents prepare / bind / step | OK; bind SỬA r10. |
| 921 | `COMMIT` xoá resident | SỬA r10: trước đó không ROLLBACK khi COMMIT lỗi. |
| 943 | `fs::symlink_status` thư mục chân dung | SỬA r10: lỗi khác "không tồn tại" làm `fail` (trước đó `ec` bị bỏ, coi như không có thư mục và đánh dấu bước 2 xong). |
| 955 | `fs::remove_all` | OK (`rm_ec`). |
| 966, 970 | `db_present` / `open` traffic | SỬA r10 / OK. |
| 985, 990 | `db_present` / `open` people_labels | SỬA r10 / OK (r8). |
| 1004-1010 | DELETE journal prepare / bind / step | OK; bind SỬA r10. |

## D. `purge_resident` và `resume_pending` (dòng 1018-1255)

| Dòng | Lệnh | Trạng thái |
|---|---|---|
| 1023 | `open` | OK. |
| 1035-1044 | `exact_row` prepare / bind / step | OK; bind SỬA r10. |
| 1080, 1126 | `journal_state` | OK (Error thì `cannot_tell`). |
| 1093, 1095, 1135, 1170 | `query_int` | OK (ba đáp án). |
| 1104-1106 | SELECT ext_id | OK; bind SỬA r10. |
| 1154-1165 | INSERT journal prepare / bind / step | OK; bind SỬA r10 (lỗi bind nghĩa là chưa xoá gì). |
| 1198 | prepare danh sách journal | OK. |
| 1202-1215 | step danh sách journal | SỬA r8 (mã cuối khác DONE thì không resume entry nào). |
| 1227 | `journal_state` mỗi entry | SỬA r8 (Error dừng cả lượt). |

## E. `cleanup_orphans` (dòng 1258-1570)

| Dòng | Lệnh | Trạng thái |
|---|---|---|
| 1267 | `open` residents.db | OK. |
| 1273-1284 | `db_present` + `open` traffic, people_labels trước khi xoá | SỬA r8 (mở trước) và r10 (`db_present` ba đáp án). |
| 1291, 1317 | `id_set` residents, embeddings | OK. |
| 1307 | `stat` thư mục chân dung | SỬA r10: lỗi khác ENOENT/ENOTDIR là `fail`, không còn bị coi là "không có thư mục". |
| 1322 | `directory_iterator` thư mục chân dung | SỬA r10: mở lỗi là `fail`; danh sách dừng giữa chừng là `note_failure`. |
| 1343 | `remove_all` thư mục mồ côi | OK (`note_failure`). |
| 1350 | `directory_iterator` thư mục của resident | SỬA r10: lỗi liệt kê là `note_failure` (trước đó vòng for không chạy mà không báo). |
| 1363 | `unlink` file chân dung thừa | OK (`note_failure`). |
| 1380 | `run_batched` match_events mồ côi | OK. |
| 1394, 1421, 1422 | `id_set`, `text_set` traffic | OK. |
| 1430 | `has_table` | SỬA r8. |
| 1436, 1443 | prepare / step của sweep | OK (mã cuối kiểm). |
| 1457-1471 | giao dịch xoá mỗi lô (BEGIN, prepare, bind, step, COMMIT) | SỬA r9 (`in_transaction`, đếm sau COMMIT); bind SỬA r10. |
| 1505 | `file_state` cho `image_metrics` | SỬA r10: "không biết" thì giữ dòng và báo lỗi (trước đó bị coi là file không tồn tại và dòng bị xoá). |
| 1516-1518 | `has_table` people / clusters / cluster_members | SỬA r8. |
| 1526, 1532 | prepare / step people liên kết | OK. |
| 1542 | `run_batched` xoá người | OK (`note_failure`). |
| 1553 | `run_batched` xoá cluster rỗng | SỬA r9. |

## F. `run_retention` (dòng 1572-1915)

| Dòng | Lệnh | Trạng thái |
|---|---|---|
| 1579 | `open` | OK. |
| 1588, 1597 | `run_batched` match_events, snapshot | OK. |
| 1613-1621 | prepare / bind / step quét cư dân không hoạt động | OK; bind SỬA r10. |
| 1632 | `journal_state` mỗi ứng viên | SỬA r9 (Error huỷ cả lượt quét trước khi xoá ai). |
| 1662-1704 | báo cáo D3: prepare 1662, bind 1668, step 1675, mở file 1686, ghi + `close` 1692-1697, `rename` 1699, `unlink` tmp 1695/1701 | SỬA r10 (blocker 2): lỗi nào cũng `fail` ("stale resident report") và báo cáo cũ không bị ghi đè (ghi file tạm rồi đổi tên). Lượt dọn vẫn chạy tiếp; kết quả cuối là thất bại. |
| 1712, 1715 | `db_present` / `open` traffic | SỬA r10 / OK. |
| 1722 | `run_batched` S8 | OK. |
| (gọi `remove_face_images`) | S7 theo tuổi | SỬA r10 (xem mục B). |
| 1754 | `purge_old_files` S7 | SỬA r10 (xem mục A). |
| 1776-1832 | quét tồn tại ảnh: prepare, bind 1783, step 1788, `file_state` 1797, `in_transaction` 1816, UPDATE prepare 1822 / bind 1828 / step 1832 | SỬA r9 (prepare, đọc dở, giao dịch, đếm sau COMMIT, con trỏ) và SỬA r10 (bind, `file_state` ba đáp án, mỗi giao dịch tối đa `batch_rows` dòng). |
| 1861, 1876 | `run_batched` S10, S11 | OK. |
| 1889, 1902 | `purge_old_files` S12, S13 | SỬA r10 (xem mục A). |

## G. `audit` và `scrub_resident_in_traffic_db` (dòng 1919-2141)

| Dòng | Lệnh | Trạng thái |
|---|---|---|
| 1923 | `open` | OK. |
| 1931 | `scalar_int` trong `count` | OK: lỗi đọc thì `readable=false`, audit thất bại. |
| 1947-1952 | `db_present` + `open` | SỬA r10 / OK. |
| 1963, 1968 | `dir_state`, `count_tree` thư mục chân dung của resident | SỬA r10: lỗi đọc thì audit báo `S4.cabin_faces` không tin cậy (trước đó đếm một phần, báo thành công). |
| 1986-1987, 2011, 2041 | `has_table` | SỬA r8. |
| 1992, 2000 | `scalar_int` people | OK. |
| 2063-2064, 2082 | `id_set` | OK. |
| 2078, 2086 | thư mục chân dung mồ côi | SỬA r10 (như trên). |
| 2102-2113 | `overdue_files`: `dir_state`, `recursive_directory_iterator`, `lstat` | SỬA r10: lỗi đọc thì đánh dấu key không đọc được thay vì đếm thiếu. |
| 2134, 2137 | `scrub...`: `db_present`, `open` | SỬA r10 / OK. |

## Ghi chú về những gì không thể thử bằng test

- **COMMIT của giao dịch chỉ đọc (dòng 895)**: một giao dịch không ghi gì thì COMMIT không thể thất bại theo cách tái hiện được bằng SQLite thật, nên chỉ sửa code (kiểm kết quả, ROLLBACK, `fail`), không có test.
- **`sqlite3_close`, `finalize`, ROLLBACK sau lỗi, `sqlite3_busy_timeout`**: kết quả không đổi quyết định nào, đã ghi "Không cần" ở trên.
- **`sqlite3_column_text` trả NULL do hết bộ nhớ**: các chỗ dùng đều coi NULL là chuỗi rỗng hoặc bỏ qua dòng (không xoá gì theo giá trị đó).
