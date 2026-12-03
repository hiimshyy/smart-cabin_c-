# Danh sách Công việc & Nhật ký Theo dõi — `face-accuracy-improvement`

## Trạng thái Tổng quan
- **Đợt hiện tại**: Phase 1 + Phase 2 — **ĐÃ TRIỂN KHAI & KIỂM THỬ XONG (`2026-12-03`)**
- **Cấu hình mục tiêu**: Sensitivity-first cho cư dân (`match_thr ≈ 0.40–0.42`, `match_margin = 0.06`, `min_confirm_hits = 2`)
- **Đợt tiếp theo**: Giám sát thực tế ~1 tuần (`2026-12-03` → `2026-12-10`) → đánh giá lại số liệu → quyết định kích hoạt Phase 3 & Phase 4

---

## Phase 1 — Nạp Mẫu Cabin Có Impostor Guard & Resident Benchmark

- [x] **1.1** Nâng cấp `promote_visitors_to_resident` trong `tools/people_ui/resident_store.py`: thêm **Impostor Guard** (`max_other_resident_sim = 0.38`, `max_stranger_sim = 0.42` đối chiếu với các cụm `verified = 1` khác trong `people_labels.db`) và chế độ `dry_run`.
- [x] **1.2** Thêm `batch_promote_linked_residents` trong `tools/people_ui/resident_store.py` (đồng bộ hàng loạt mọi cư dân đã liên kết `verified = 1`, chọn đa dạng `diversity_max_sim = 0.82`).
- [x] **1.3** Thêm `compute_resident_id_benchmark` trong `tools/people_ui/benchmark.py` (so sánh `id_photo` only vs `id_photo + cabin` hiện có trên 10+ cư dân và toàn bộ người lạ `verified`).
- [x] **1.4** Nối API `POST /api/residents/sync-linked-cabin`, trả `resident_eval` trong `GET /api/benchmark` (`tools/people_ui/server.py`), thêm nút **Xem trước / Đồng bộ mẫu cabin** ở tab **Cư dân** và bảng **Resident Benchmark** ở tab **Benchmark FAR/FRR** (`index.html`, `app.js`).
- [x] **1.5** Điều chỉnh `ResidentSelfEnrollConfig::min_trusted_sim` từ `0.55f` → `0.45f` trong `src/resident_self_enroll.h`.
- [x] **1.6** Bổ sung unit test cho Phase 1 trong `tests/test_people_ui.py` (Impostor Guard chặn mẫu gần người lạ / cư dân khác, `dry_run`, batch sync, `resident_eval` benchmark — **14/14 PASS**).
- [x] **1.7** Nâng cấp màn hình **Xem trước đồng bộ cabin** thành thẻ đối chiếu trực quan: đọc chỉ-đọc ảnh gốc `id_photo` từ `/home/orangepi/faces` qua `/id-faces/...` (`--id-faces-dir`), hiển thị 1 ảnh gốc dạng avatar ngay trong `div.resident-card-head` cạnh tên cư dân, gộp nút thành **"Xem trước & Đồng bộ mẫu cabin"**, có checkbox chọn/bỏ chọn từng ảnh, nút Thùng rác, mục thu gọn ảnh bị Impostor Guard chặn kèm lý do (chỉ xem), và nạp chọn lọc qua `selected_keys_by_resident` (**16/16 PASS**).
- [x] **1.8** Gom thống nhất các chuyến đã nhận diện thành công (`identity_kind = 'resident'`) vào Tab *Mọi người* (`ensure_resident_clusters` tự tạo cụm `verified = 1` cho cư dân chưa có cụm và gộp ảnh vào cụm sẵn có, gắn nhãn `Tự nhận diện · sim`, liên kết cụm trên Tab *Kho ảnh*, bảo toàn khi recluster, và hỗ trợ Tách/Chuyển cụm để sửa ảnh nhận nhầm — **17/17 PASS**).

---

## Phase 2 — C++ Multi-Frame Track Embedding Fusion, Top-2 Margin & 2-Hit Latch

- [x] **2.1** Tạo `src/track_recog_accumulator.h` và `src/track_recog_accumulator.cpp` (tích lũy tối đa `K = 5` vector theo `track_id`, L2-normalized quality-weighted fusion, kiểm tra top-2 margin `0.06f`, đếm `min_confirm_hits = 2` lần khớp độc lập).
- [x] **2.2** Thêm tham số CLI `--match-margin <float>` (mặc định `0.06f`) và `--min-confirm-hits <int>` (mặc định `2`) trong `src/app_config.h` và `src/app_config.cpp`.
- [x] **2.3** Tích hợp `TrackRecogAccumulator` và `match_engine.match_top2(...)` vào `src/main.cpp`:
  - Đánh giá chất lượng khuôn mặt trước khi tích lũy/khớp; dùng vector hợp nhất `fused_emb`.
  - Chỉ chốt `tracker->record_recognition(tid, rid, ...)` khi `decision.should_latch == true`.
  - Rút ngắn retry (`~180ms`) khi track ở trạng thái `tentative` để xác nhận nhanh trong ~0.4–0.6s.
  - Dọn `recog_acc` khi track hết hạn hoặc cư dân bị hot-reload/invalidate.
- [x] **2.4** Cập nhật `Makefile` (compile `src/track_recog_accumulator.cpp`) và viết unit test C++ `tests/test_track_recog_accumulator.cpp` (**15/15 PASS**), đăng ký vào `tests/run_tests.sh`.
- [x] **2.5** Biên dịch `make -j4` sạch lỗi, chạy toàn bộ bộ test C++ (`tests/run_tests.sh`) và Python (`tests/test_people_ui.py` **14/14 PASS**).
- [x] **2.6** Thu thập khung hình sắc nét nhất + lưu `face_quality`/`face_embedding` trên `passenger_trips` cho cả chuyến đã nhận diện là cư dân (`identity_kind = 'resident'`, chế độ `--traffic-save-faces all`), và nối vào `batch_promote_linked_residents` (qua Impostor Guard + Diversity Gate + loại ảnh trong Thùng rác) để mọi cư dân đều làm dày được tập mẫu cabin (C++ `test_traffic_log_writer` + Python `test_people_ui.py` **15/15 PASS**).

### Kết quả Dry-Run thực tế trước khi bật sản xuất (`2026-12-03`)
- `batch_promote_linked_residents` trên 10 cư dân liên kết: đề xuất nạp **+14 mẫu cabin an toàn** (tổng `1 → 15` mẫu cabin), **Impostor Guard đã chặn 8 mẫu rủi ro gần người lạ**.
- Resident Benchmark sau đồng bộ (với `margin = 0.06`, `508` mẫu người lạ `verified`):
  - `thr = 0.40`: TAR tăng **`18.2%` → `69.7%`** · `wrong_resident = 0` · Stranger-FAR **`0.39%` (2/508)**
  - `thr = 0.42`: TAR tăng **`12.1%` → `69.7%`** · `wrong_resident = 0` · Stranger-FAR **`0.00%` (0/508)** ← *điểm cân bằng nhạy + sạch tối ưu đề xuất*
  - `thr = 0.45`: TAR tăng **`12.1%` → `69.7%`** · `wrong_resident = 0` · Stranger-FAR **`0.00%` (0/508)**

---

## Giai đoạn Giám sát Thực tế (~1 tuần: dự kiến `2026-12-03` → `2026-12-10`)

- [ ] **M.1** Chạy **Đồng bộ mẫu cabin (Impostor Guard)** trên People UI cho 10+ cư dân đã liên kết, đối chiếu kết quả bảng **Resident Identification Benchmark**.
- [ ] **M.2** Cập nhật `cabins.match_thr` từ `0.35` lên `0.40–0.42` theo số liệu benchmark thực tế (sau khi đã nạp mẫu cabin), restart `face-recog-app.service`.
- [ ] **M.3** Theo dõi logs thực tế 1 tuần và điền bảng kết quả bên dưới để chốt Phase 3 & Phase 4:

| Ngày | Số cư dân có mẫu cabin | `match_thr` / `margin` | Ghi nhận nhận diện đúng / bỏ sót | Ghi nhận gọi nhầm người lạ (FP) | Số ảnh PNG mới thu thập |
|---|---|---|---|---|---|
| 2026-12-03 (Baseline) | 1 / 14 | `0.35` / `0.00` | Held-out TAR `38.1%` (`id_photo` only) | 1-frame latch rủi ro cao | 80 PNG |
| *(Cập nhật sau 1 tuần)* | — | — | — | — | — |

---

## Phase 3 — Export Dataset Chuẩn & NPU A/B Benchmark *(Chờ sau giám sát 1 tuần)*

- [ ] **3.1** Tạo `tools/export_curated_dataset.py` (xuất `datasets/cabin_curated_<date>/person_XXXX/`, `manifest.json`, `pairs_eval.json`, không PII).
- [ ] **3.2** Tạo `src/eval_recog.cpp` + `tools/benchmark_nbg.py` chạy trực tiếp `.nb` trên NPU A733 để so sánh TAR@FAR, EER và latency p50/p95.

---

## Phase 4 — Nâng cấp Backbone / Quantization & Domain Fine-Tuning *(Chờ sau Phase 3)*

- [ ] **4.1** Convert & đo A/B các backbone `w600k_r50` / `glint360k_r50` / `AdaFace IR-50` và bản `INT16` sang `.nb` bằng Acuity/Vivante toolkit trên PC/server.
- [ ] **4.2** Thử nghiệm Domain Adaptation / Fine-tuning bằng tập ảnh PNG 512px + 39k hard-negative `cannot_link` khi tập dữ liệu đủ mật độ.
