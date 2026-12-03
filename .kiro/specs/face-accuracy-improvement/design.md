# Thiết kế Kỹ thuật — `face-accuracy-improvement`

## 1. Kiến trúc Tổng thể Vòng lặp Cải thiện Độ chính xác

```mermaid
flowchart LR
    CAM["Camera Cabin\n(512px PNG lossless)"] --> ACC["Phase 2: TrackRecogAccumulator\n(Quality-weighted Multi-frame Fusion)"]
    ACC --> TOP2["MatchEngine::match_top2\n(thr + runner-up margin)"]
    TOP2 --> LATCH["2-Hit Confirmation Latch\n(ByteTracker + InteractionManager)"]
    LATCH --> SELF["ResidentSelfEnroller\n(min_trusted=0.45, margin=0.15)"]
    LATCH --> TRF["db/traffic.db\n(passenger_trips + visitors)"]
    TRF --> PUI["People UI\n(92+ verified, 39k cannot_link)"]
    PUI --> PROMO["Phase 1: Impostor-Guarded\nBatch Cabin Promotion"]
    PROMO --> RDB["db/residents.db\n(hot-reload 1s)"]
    RDB --> TOP2
    PUI -. "Sau 1 tuần giám sát" .-> PH3["Phase 3 & 4:\nExport Dataset -> eval_recog NPU\n-> Backbone R50/AdaFace/INT16"]
```

---

## 2. Thiết kế Phase 1 — Impostor-Guarded Cabin Promotion & Resident Benchmark

### 2.1. Impostor Guard trong `tools/people_ui/resident_store.py`
Mở rộng `promote_visitors_to_resident(...)` với các tham số mới (có giá trị mặc định tương thích ngược hoàn toàn với API và unit test hiện có):
- `labels_store: Optional[PeopleStore] = None`
- `impostor_guard: bool = True`
- `max_other_resident_sim: float = 0.38`
- `max_stranger_sim: float = 0.42`
- `diversity_max_sim: float = 0.82` (khi `batch_promote_linked_residents` gọi; giữ mặc định `0.88` cho API đơn lẻ nếu caller không truyền)
- `dry_run: bool = False`

Luồng lọc ứng viên cho cư dân `R`:
1. Nạp ma trận vector của **mọi cư dân khác** (`resident_id != R`, `active = 1`) từ `db/residents.db` → `other_res_mat`.
2. Nếu `labels_store` được cung cấp: nạp vector của **tất cả cụm `verified = 1`** có `linked_resident_id IS NULL OR linked_resident_id != R` từ `db/traffic.db` → `stranger_mat`.
3. Xếp hạng ứng viên theo `(cover_quality, trip_count, -visitor_id)` giảm dần.
4. Với mỗi ứng viên `cand` (vector đơn vị `vec`):
   - Kiểm tra trần `max_total_cabin` → nếu vượt: `skipped_cap++`.
   - Kiểm tra độ đa dạng (`max(vec @ existing_vecs) >= diversity_max_sim`) → nếu trùng góc: `skipped_duplicate++`.
   - Nếu `impostor_guard == True`:
     - Nếu `other_res_mat` không rỗng và `max(other_res_mat @ vec) >= max_other_resident_sim` → `skipped_impostor_resident++`, bỏ qua.
     - Nếu `stranger_mat` không rỗng và `max(stranger_mat @ vec) >= max_stranger_sim` → `skipped_impostor_stranger++`, bỏ qua.
   - Nếu `dry_run == False`: ghi `INSERT INTO embeddings (..., source='cabin', ...)` và copy ảnh chân dung `.png`/`.jpg` vào `db/resident_cabin_faces/<rid>/emb_<id>.<ext>`.
5. Trả về đầy đủ bộ đếm (`added`, `skipped_duplicate`, `skipped_cap`, `skipped_impostor_resident`, `skipped_impostor_stranger`, `total_cabin`, `dry_run`).

### 2.2. Đồng bộ hàng loạt `batch_promote_linked_residents(...)`
- Quét tất cả bản ghi `people` có `verified = 1 AND linked_resident_id IS NOT NULL` trong `db/people_labels.db`.
- Lấy toàn bộ `visitor_id` hiện thuộc cụm của người đó (kết hợp `visitor_overrides` và `cluster_members`).
- Chạy `promote_visitors_to_resident(..., max_add=max_per_resident, max_total_cabin=max_total_cabin, diversity_max_sim=0.82, impostor_guard=True, dry_run=dry_run)` dùng chung `visitors` & `stranger_mat` đã nạp 1 lần để tốc độ < 100ms.
- Endpoint mới `POST /api/residents/sync-linked-cabin`: nhận `{dry_run, max_per_resident, max_total_cabin, max_other_resident_sim, max_stranger_sim, selected_keys_by_resident?}`.
- Trên tab **Cư dân (`residents.db`)**:
  - Đọc chỉ-đọc ảnh đăng ký gốc `id_photo` từ `/home/orangepi/faces` (theo cấu trúc `floor_*/<ext_id>/` của `face_core.js`, cấu hình được qua `--id-faces-dir`, phục vụ an toàn qua `/id-faces/...` chặn path traversal và file ngoài ảnh) để hiển thị trên từng thẻ cư dân và làm chuẩn đối chiếu.
  - Màn hình **Xem trước đồng bộ cabin** hiển thị **thẻ đối chiếu trực quan từng cư dân**: bên trái là ảnh `id_photo` gốc + ảnh `cabin` hiện có; bên phải là lưới ảnh ứng viên sắp thêm (kèm nguồn `Cụm visitor` / `Lượt cư dân`, điểm `Q`, `khớp`), có checkbox chọn/bỏ chọn từng ảnh, nút **Thùng rác** cho ảnh lỗi, mục thu gọn **"Ảnh bị Impostor Guard chặn (N)"** chỉ xem kèm lý do chặn cụ thể, và nút **"Xác nhận nạp X ảnh đã chọn"** gửi `selected_keys_by_resident` (backend vẫn chạy lại đầy đủ Impostor Guard + Diversity Gate trước khi ghi).
- **Gom thống nhất ảnh lượt nhận diện cư dân (`identity_kind = 'resident'`) vào Tab *Mọi người***:
  - `ensure_resident_clusters()` ([clustering.py](file:///home/orangepi/face_recog_app/tools/people_ui/clustering.py)) tự động đồng bộ mỗi khi mở/làm mới Tab *Mọi người*, *Kho ảnh*, *Nạp khách mới* hoặc *Phân cụm lại*: cư dân chưa có cụm (như `#6`, `#10`) tự được tạo cụm `verified = 1` gắn sẵn `linked_resident_id`; cư dân đã có cụm (như `#14`, `#16`) được gộp thẳng toàn bộ ảnh lượt `resident` (có nhãn `Tự nhận diện · sim`) vào chung 1 cụm.
  - Hỗ trợ đầy đủ đặt Cover, Cắt ảnh, Thùng rác, và **Tách cụm / Chuyển cụm** (`detach_resident_trips_to_visitors` trong [photo_ops.py](file:///home/orangepi/face_recog_app/tools/people_ui/photo_ops.py)) để sửa ngay nếu app C++ nhận diện nhầm người lạ thành cư dân.

### 2.3. Resident Identification Benchmark trong `tools/people_ui/benchmark.py`
- Thêm hàm `compute_resident_id_benchmark(traffic_db_path, resident_db_path, store, thresholds=..., margin=0.06)`:
  - Đánh giá trên các cụm `verified = 1`:
    - Nhóm **Cư dân (`genuine`)**: các vector của cụm `verified = 1` có `linked_resident_id` đang active trong `db/residents.db` (tách riêng 2 kịch bản: `id_photo_only` vs `current_db` đang gồm `id_photo + cabin` thực tế!).
    - Nhóm **Người lạ (`stranger`)**: toàn bộ vector của các cụm `verified = 1` không phải cư dân.
  - Tính cho mỗi ngưỡng (`0.30..0.60`): `tar_pct`, `wrong_resident`, `stranger_far_pct`, `stranger_fp`, cả ở chế độ không margin và có `margin = 0.06`.
- Trả kèm trong `GET /api/benchmark` dưới key `resident_eval` và hiển thị thêm bảng trực quan trên tab **Benchmark FAR/FRR**.

---

## 3. Thiết kế Phase 2 — C++ Multi-Frame Fusion, Top-2 Margin & 2-Hit Latch

### 3.1. `TrackRecogAccumulator` (`src/track_recog_accumulator.h/.cpp`)
Cấu trúc độc lập, thuần C++17, không phụ thuộc NPU/OpenCV, dễ unit-test:

```cpp
struct TrackRecogConfig {
    int    max_samples             = 5;      // số mẫu tối đa giữ trên 1 track
    double min_sample_interval_ms  = 150.0;  // giãn cách tối thiểu giữa 2 mẫu
    int    min_confirm_hits        = 2;      // số lần khớp độc lập liên tiếp để chốt latch
    float  strong_single_thr_bonus = 0.14f;  // sim >= thr + 0.14 cho phép chốt nhanh nếu cần
    float  match_margin            = 0.06f;  // best_sim - runner_up_sim tối thiểu
    float  margin_bypass_bonus     = 0.12f;  // bỏ qua margin nếu best_sim >= thr + 0.12
    double tentative_retry_ms      = 180.0;  // rút ngắn retry khi track chưa latch
};
```

Phương thức chính:
- `std::vector<float> add_and_fuse(int track_id, const std::vector<float>& emb, float quality, double now_ms, int& sample_count_out)`:
  - Nếu `now_ms - last_sample_ms >= min_sample_interval_ms` (hoặc `samples.empty()`): lưu `(emb, weight = max(quality, 0.25f))`; nếu vượt `max_samples`, thay mẫu có trọng số thấp nhất (hoặc cũ nhất nếu trọng số tương đương).
  - Trả về vector hợp nhất `normalize(sum(w_i * emb_i))`.
- `TrackMatchDecision evaluate_and_record(int track_id, const MatchTop2& top2, float match_thr, double now_ms)`:
  - Kiểm tra `best.resident_id >= 0 && best.similarity >= match_thr`.
  - Kiểm tra `margin_ok`: không có `runner_up` (`runner_up.resident_id < 0`) HOẶC `(best.similarity - runner_up.similarity) >= cfg_.match_margin` HOẶC `best.similarity >= match_thr + cfg_.margin_bypass_bonus`.
  - Nếu đạt cả 2:
    - Nếu `candidate_rid == best.resident_id`: tăng `confirm_hits++`, cập nhật `best_sim = max(best_sim, best.similarity)`.
    - Ngược lại: đặt `candidate_rid = best.resident_id`, `confirm_hits = 1`, `best_sim = best.similarity`.
    - `should_latch = (confirm_hits >= cfg_.min_confirm_hits) || (sample_count >= 2 && best.similarity >= match_thr + cfg_.strong_single_thr_bonus)`.
  - Nếu không đạt: reset `confirm_hits = 0`, `candidate_rid = -1`, `should_latch = false`.
- `void prune_inactive(const std::vector<int>& active_track_ids)` và `void reset_track(int track_id)` (gọi khi catalog reload / `invalidate_residents`).

### 3.2. Cập nhật `ByteTracker` & `src/main.cpp`
- Trong `ByteTracker::record_recognition` ([byte_tracker.cpp](file:///home/orangepi/face_recog_app/src/byte_tracker.cpp)):
  - Thay vì luôn đặt `latched = true` ngay khi `resident_id >= 0`, giữ tương thích ngược bằng cách:
    - `main.cpp` chỉ truyền `rid >= 0` vào `tracker->record_recognition(...)` khi `decision.should_latch == true` (tức là đã qua đủ `2-hit` + `multi-frame fusion` + `top-2 margin`), còn khi ở trạng thái `tentative` (`hits == 1`, chưa latch):
      - `ByteTracker` vẫn giữ `latched = false` nên **tiếp tục chạy nhận diện lại sau `tentative_retry_ms` (~180ms)**!
      - Khi gọi `needs_recognition`, nếu `TrackRecogAccumulator::is_tentative(track_id)` đang đúng và `now_ms - last_attempt >= tentative_retry_ms`, `main.cpp` kích hoạt `need_recog = true` để tích lũy nhanh frame thứ 2–3 mà không phải chờ `unknown_retry_ms` (1000ms)!
  - Khi `resident_db` hot-reload xóa/sửa cư dân (`invalidate_residents`): đồng thời gọi `recog_acc.reset_track(tid)` cho các track bị ảnh hưởng.
- Thêm cờ CLI `--match-margin <float>` (mặc định `0.06f`) và `--min-confirm-hits <int>` (mặc định `2`) trong `AppConfig` (`src/app_config.h/.cpp`) để dễ tinh chỉnh trong tuần giám sát mà không cần biên dịch lại.

### 3.3. Cập nhật `ResidentSelfEnrollConfig` & Thu thập Ảnh/Embedding Chuyến Cư dân (`2026-12-03`)
- Hạ `min_trusted_sim` từ `0.55f` xuống `0.45f` trong [resident_self_enroll.h](file:///home/orangepi/face_recog_app/src/resident_self_enroll.h#L10) để cư dân sau khi đã được xác nhận 2-hit + multi-frame fusion có thể tự tích lũy thêm các góc PNG 512px mới.
- **Thu thập khung hình sắc nét nhất & lưu `face_embedding` cho cả chuyến cư dân (`identity_kind = 'resident'`)**:
  - Trước đây: khi cư dân đã `latched`, vòng lặp chính ngừng lấy mẫu khung nét hơn (nên nhiều chuyến không có ảnh hoặc dính khung mờ lúc mới bước vào cửa), và `TrafficLogWriter` vứt bỏ vector `embedding` của chuyến `resident` sau khi lưu PNG — khiến nút **Đồng bộ mẫu cabin** không thấy được các ảnh `Cư dân #...` trong Tab *Kho ảnh* (đặc biệt với cư dân hay được nhận diện thẳng, không tạo cụm visitor).
  - Cải tiến:
    1. Trong [main.cpp](file:///home/orangepi/face_recog_app/src/main.cpp): khi `traffic_save_faces == All`, các track cư dân đã `latched` vẫn được kiểm tra chất lượng CPU định kỳ mỗi `400 ms` và chỉ trích NPU thêm khi xuất hiện khung nét hơn (`fq.quality > best_q + 0.08f`, hoặc chuyến chưa có mẫu nào), đồng thời nạp cả cho `TripAssembler` (lấy PNG 512px sắc nét nhất) lẫn `maybe_self_enroll`.
    2. Trong [traffic_schema.sql](file:///home/orangepi/face_recog_app/db/traffic_schema.sql), [trip_assembler.h](file:///home/orangepi/face_recog_app/src/trip_assembler.h), [traffic_db.cpp](file:///home/orangepi/face_recog_app/src/traffic_db.cpp), [traffic_log_writer.cpp](file:///home/orangepi/face_recog_app/src/traffic_log_writer.cpp): thêm cột `face_quality REAL` và `face_embedding BLOB` (forward-migration idempotent trên `passenger_trips`) lưu đúng vector 512-d ứng với ảnh PNG đã lưu.
    3. Trong [resident_store.py](file:///home/orangepi/face_recog_app/tools/people_ui/resident_store.py) & [photo_ops.py](file:///home/orangepi/face_recog_app/tools/people_ui/photo_ops.py): `batch_promote_linked_residents` gộp thêm ứng viên từ các chuyến `identity_kind = 'resident'` chưa bị xóa thùng rác có `face_embedding` + `face_image` (`identity_sim >= 0.42`), vẫn đi qua đủ Diversity Gate + Impostor Guard + trần cabin; khi xóa vĩnh viễn ảnh trong thùng rác cũng xóa sạch `face_embedding = NULL`.

---

## 4. Kế hoạch Giám sát Thực tế 1 Tuần & Tiêu chí Quyết định Phase 3–4

Sau khi triển khai Phase 1 + Phase 2, vận hành thực tế **7 ngày** và ghi nhận số liệu vào bảng theo dõi trong `tasks.md`:

| Chỉ số theo dõi (7 ngày) | Mốc Baseline (03/12) | Mục tiêu sau Phase 1+2 | Ngưỡng kích hoạt Phase 3+4 |
|---|---|---|---|
| **Resident TAR (held-out / thực tế)** | `23.8%–38.1%` | `≥ 65%–75%` | `< 80%` hoặc cư dân vẫn phải đứng chờ lâu |
| **Gọi nhầm tầng cho người lạ (FP / tuần)** | — | `≤ 1–2 lần/tuần` | `> 2 lần/tuần` |
| **Số ảnh PNG 512px đã phân cụm** | `80 ảnh` | `~500–800 ảnh` | Đủ `≥ 500 PNG` / `≥ 120` người để benchmark & fine-tune |
| **Thời gian xác nhận từ lúc vào cabin** | 1 frame (nhiễu) | `~0.4–0.8s` (2-hit ổn định) | Nếu trễ > 1.5s thì tinh chỉnh `tentative_retry_ms` |

**Quyết định sau 1 tuần**:
- Nếu TAR thực tế đạt kỳ vọng và gọi nhầm ≈ 0: chỉ cần duy trì phân cụm định kỳ qua tab **Kho ảnh → Chưa phân cụm**.
- Nếu muốn đẩy TAR lên **85%–95%+** ở `FAR ≈ 0%`: kích hoạt **Phase 3** (`export_curated_dataset.py` + `eval_recog`) và **Phase 4** (convert `w600k_r50` / `AdaFace IR-50` / `INT16` sang `.nb` trên PC/server Acuity của bạn, đo A/B bằng `benchmark_nbg.py`).
