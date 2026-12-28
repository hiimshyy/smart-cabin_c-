# Kế hoạch Cải thiện Độ chính xác Các Mô hình AI & Chuẩn hóa Triển khai Thương mại

**Ngày lập:** 28/12/2026  
**Trạng thái:** Kế hoạch kỹ thuật đã chốt định hướng (chờ duyệt để triển khai từng Phase)  
**Liên quan:** [Lựa chọn phần cứng cụm nhiều thang máy](hardware_selection_multi_elevator.md) · [Spec cải thiện nhận diện đợt 1](../.kiro/specs/face-accuracy-improvement/)

---

## Mục tiêu & Hiện trạng Đo đạc Thực tế (28/12/2026)

### 1. Hiện trạng định lượng trên cabin thật (104 cư dân hoạt động)

Kiểm toán trực tiếp `db/residents.db`, `db/traffic.db`, `db/people_labels.db` và nhật ký chạy thực tế `logs/face-cabin-2026-12-28.log` cho thấy 3 nút thắt cốt lõi của 3 mô hình AI hiện tại:

| Ưu tiên | Mô hình AI | Hiện trạng trên Orange Pi 4 Pro (A733) | Điểm nghẽn đo được thực tế |
|---|---|---|---|
| **P0** | **Face Recognition** | `w600k_mbf_uint8_a733.nb` (2.7 MB, UINT8, 1–9 lần/lượt đi, P95 `3.7 ms`) | Trên **104 cư dân** (`1.200` mẫu cư dân, `472` mẫu khách lạ `verified`, ngưỡng `0.42`, `margin = 0.06`):<br>• **Chỉ `id_photo` (kịch bản khách hàng mới dùng ngày đầu):** TAR = **`62.2%`**, nhầm cư dân = **`3.17%` (38/1200)**, **Stranger-FAR = `25.0%` (118/472)**.<br>• **Hiện tại (`30/104` người có mẫu cabin):** TAR = **`67.3%`**, nhầm cư dân = **`1.08%`**, **Stranger-FAR = `10.17%` (48/472)**.<br>• Kể cả nâng ngưỡng lên `0.50`: TAR tụt còn **`55.3%`** mà Stranger-FAR vẫn **`1.91%`**.<br>→ MobileFaceNet UINT8 đã chạm trần phân tách khi gallery tăng lên `100–500` người. |
| **P1** | **Face Detection** | `scrfd_2.5g_bnkps640_uint8_a733.nb` (926 KB, ~10.7 ms) | **`54.6%` lượt đi (`5.991/10.974`) bị xếp `unidentified`** (`avg_sharpness = 213`, `avg_quality = 0.499`). Toàn khung `1920×1080` bị nén `3×` về `640×640` khi chạy SCRFD, làm mặt phía sau cabin chỉ còn ~`35–45 px`, mốc 5 điểm kém chính xác; cộng thêm `face_align.cpp` dùng `cv::LMEDS` thay vì Umeyama L2 chuẩn InsightFace. |
| **P2** | **Person & Animal Detection** | `yolov5s_rt_uint8_a733.nb` (5.4 MB, ~36–65 ms) | Đang gánh ByteTrack, Line v2 Occupancy, SOS-1 (chó/mèo) và SOS-2 (té ngã). Trong `model/person_det/` đã có sẵn `yolo11s_uint8_a733.nb` (7.8 MB) và `yolox_s_sim_uint8_a733.nb` (6.8 MB) nhưng `yolo_post.cpp` chỉ hỗ trợ giải mã anchor YOLOv5. |

### 2. Mục tiêu KPI & Ràng buộc đã thống nhất

| Trục | Yêu cầu chốt |
|---|---|
| **Phần cứng (2 chặng)** | **Chặng 1:** tối ưu tối đa trên **Orange Pi 4 Pro (A733, 3 TOPS VIPLite `.nb`)**, giữ nhiệt `CPU < 70°C` và mượt `≥ 15–20 FPS`.<br>**Chặng 2:** dùng chung **1 codebase C++** với lớp `InferenceBackend` (`BACKEND=viplite` / `BACKEND=rknn`) cho **Orange Pi 5 Plus (RK3588, 6 TOPS 3 lõi NPU, FP16 gốc, RGA crop/resize)**. |
| **Triển khai khách hàng** | Quy mô **100–500 cư dân/tòa nhà**; khách hàng chỉ cần upload **1–3 ảnh chân dung** qua web/app, **không cần gán nhãn tay trong People UI** (**Zero-Touch** tự kiểm tra chất lượng ảnh, tự chuẩn hóa ngưỡng, tự học góc cabin an toàn, 1 lệnh nâng cấp model OTA). |
| **KPI Face Recognition** | **An toàn gọi tầng tuyệt đối:** `Stranger-FAR < 0.2%`, `Wrong-Resident < 0.1%`, đồng thời **TAR đa khung hình ≥ 90–95%** ngay cả khi mới chỉ có `id_photo` + tự học zero-touch. |
| **Chiến lược model** | Ưu tiên **backbone pretrained mạnh** tổng quát cho mọi tòa nhà (`AdaFace IR-50` / `Glint360k R50` / `w600k_r50` — **INT16** trên A733, **FP16** trên RK3588). Chỉ fine-tune thích nghi góc trần nếu bản pretrained chưa đạt KPI trên tập benchmark vàng 145 người. |

### 3. Sơ đồ kiến trúc tổng thể sau nâng cấp

```mermaid
flowchart TD
    Cam["IP Camera 1080p\n(RTSP / V4L2)"] --> Pre["Preprocess\n(CPU A733 / RGA RK3588)"]
    Pre --> DetP["P2: Person & Animal Det\nYOLOv5s / YOLO11s (anchor-free)\nvia InferenceBackend"]
    DetP --> BT["ByteTrack + Occupancy Line v2\n+ SOS-1 Pet + SOS-2 Fall"]
    Pre --> DetF1["P1 Stage 1: Full-frame SCRFD\n(2.5G A733 / 10G RK3588)"]
    BT -->|"Track thiếu mặt / mặt < 80px"| DetF2["P1 Stage 2: Person-ROI Crop\n(Native 1080p upper-body -> SCRFD)"]
    DetF1 --> Align["Umeyama 5-pt Align 112x112\n+ FaceQuality Gate"]
    DetF2 --> Align
    Align --> Recog["P0: FaceRecog Backbone\nAdaFace IR-50 / Glint360k R50\n(INT16 A733 / FP16 RK3588)\n+ Optional Flip-TTA"]
    Recog --> Acc["TrackRecogAccumulator\n(Multi-frame Quality-Weighted Fusion)"]
    Acc --> Match["MatchEngine + Adaptive S-Norm\n(Fixed No-PII Cohort Bank)\n+ Top-2 Margin + 2-Hit Latch"]
    Match -->|"Matched + Cohort Guard OK"| Self["Zero-Touch Self-Enroll\n(db/residents.db + model_id)"]
    Match --> Floor["FloorCallCoordinator\n(Gọi tầng tự động)"]

    subgraph Backend["Unified C++ InferenceBackend"]
        VIP["BACKEND=viplite\nOrange Pi 4 Pro (A733 .nb)"]
        RKNN["BACKEND=rknn\nOrange Pi 5 Plus (RK3588 .rknn\nCore 0/1/2 Pinning + FP16)"]
    end
```

---

## Lưu ý Ràng buộc Kỹ thuật Quan trọng

> [!IMPORTANT]
> **Thứ tự triển khai 4 Phase:**
> 1. **Phase 1 — Bộ Benchmark Vàng & Đo A/B NPU:** khóa thước đo chuẩn trên **145 cụm verified** thật của tòa nhà (zero PII) trước khi sửa bất kỳ model nào.
> 2. **Phase 2 — Nâng cấp Pipeline C++ & Hạ tầng Zero-Touch Khách hàng:** sửa Umeyama align, thêm Flip-TTA, thêm Adaptive S-Norm (Cohort Bank), siết Cohort Impostor Guard cho Self-Enroll, thêm `model_id` (schema v5) + công cụ `reembed_residents` 1 lệnh + báo lỗi chất lượng ảnh rõ ràng trong `add_person` / `enroll_bridge.js`.
> 3. **Phase 3 — Nâng cấp 3 Mô hình AI (P0 → P1 → P2):** convert & benchmark A/B `AdaFace IR-50` / `Glint360k R50` / `w600k_r50` (INT16 trên A733), triển khai Person-ROI 2-stage Face Detection, và hỗ trợ giải mã `YOLO11s` trong `yolo_post.cpp`.
> 4. **Phase 4 — Tách `InferenceBackend` & Port sang Orange Pi 5 Plus (`RK3588`):** triển khai `backend_rknn.cpp` (FP16 FaceRecog + core pinning 0/1/2 + RGA crop/resize + script Docker build RK3588).

> [!WARNING]
> **Các ràng buộc bắt buộc khi đổi model Face Recognition (Phase 2 & 3):**
> - **Không bao giờ trộn vector của 2 model khác nhau** trong `db/residents.db`: schema v5 sẽ lưu `model_id` và `face_recog_app` chỉ nạp embedding khớp `model_id` đang chạy (hoặc cảnh báo rõ nếu chưa chạy `reembed_residents`).
> - **Kiểm chứng thứ tự kênh màu `BGR` vs `RGB`:** hệ thống hiện tại truyền `--recog-bgr` vì `.nb` cũ (`w600k_mbf`) được export theo kênh BGR của Acuity. Mọi model `.nb` / `.rknn` mới bắt buộc phải qua script kiểm tra tương đồng cosine với ONNX gốc trên CPU (`verify_model_parity.py`, yêu cầu `cos >= 0.985` ở FP16/INT16 và `>= 0.96` ở UINT8) trước khi dùng.
> - **Quy tắc vận hành Orange Pi (`AGENTS.md`):** mọi bước biên dịch C++ (`make`, `g++`, `tests/run_tests.sh`, `clang-tidy`) và convert/train model đều thực hiện trên **máy dev GPU** (`scripts/docker_build.ps1` / `.sh`), KHÔNG biên dịch trên Orange Pi đang chạy production.

---

## Chi tiết Các Giai đoạn Triển khai

### Phase 1 — Bộ Benchmark Vàng (No-PII) & Công cụ Đo A/B Trên NPU Thật

Mục tiêu: Biến tài sản ground-truth hiện tại (**145 người verified**, **104 cư dân liên kết**, **~1.600 ảnh PNG/JPG còn trên đĩa**, **39.692 cặp hard-negative `cannot_link`**) thành bộ chuẩn đo lường lặp lại được cho cả A733 (`.nb`), RK3588 (`.rknn`) và ONNX (CPU/GPU máy dev).

#### `[NEW]` `tools/export_curated_dataset.py`
- Đọc `db/people_labels.db`, `db/traffic.db`, `db/residents.db` (chỉ đọc — read-only) và xuất ra `datasets/cabin_eval_<date>/` (thêm `datasets/` vào [`.gitignore`](../.gitignore)):
  - Thư mục ảnh: `id_photos/res_<id>/...` (từ `/home/orangepi/faces/`), `cabin_verified/p_<pid>/...` (từ `db/traffic_faces/` + `db/resident_cabin_faces/`). **Tuyệt đối không ghi tên/căn hộ/PII** — chỉ dùng mã số.
  - Xuất `manifest.json` (danh sách ảnh, `person_id`, `resident_id`, `source`, `sharpness`, `det_score`, `ext`, `split = gallery|probe|val_unseen`).
  - Xuất `eval_protocol.json`:
    - **Protocol A (1:1 Verification):** toàn bộ cặp cùng người + toàn bộ cặp hard-negative từ bảng `constraints (cannot_link)` + cặp ngẫu nhiên khác người.
    - **Protocol B (1:N Open-Set Building Simulation — sát thực tế khách hàng nhất):** Gallery chỉ gồm `id_photo` của 104 cư dân (và mô phỏng mở rộng lên `300–500` người bằng distractor embeddings); Probe gồm các ảnh cabin của 104 cư dân (`genuine`) + các cụm người lạ `verified` (`stranger`), đo cả **đơn khung hình** lẫn **đa khung hình (2–3 ảnh/lượt)**.

#### `[NEW]` `src/eval_recog.cpp` & `[MODIFY]` [`Makefile`](../Makefile)
- Công cụ CLI độc lập (target `eval_recog` trong `Makefile`):
  - Chạy **đúng 100% pipeline sản phẩm** (`SCRFD` → `align_face_112` → `FaceRecognizer::extract`, hỗ trợ `--flip-tta`, `--recog-bgr`) trên toàn bộ ảnh trong `manifest.json`.
  - Xuất file nhị phân `embs_<model_tag>.bin` + `timing.json` (p50 / p95 / max latency ms/ảnh trên NPU thật, nhiệt độ bắt đầu/kết thúc).

#### `[NEW]` `tools/benchmark_models.py`
- Đọc kết quả của 2+ model (từ `eval_recog` trên A733/RK3588 hoặc ONNXRuntime trên máy dev), tự tính và so sánh:
  - `TAR@FAR=0.01%`, `TAR@FAR=0.1%`, `TAR@FAR=1%`, `EER`.
  - Bảng **1:N Open-Set** (`TAR`, `Wrong-Resident %`, `Stranger-FAR %`) theo 2 chế độ: **Raw Cosine** vs **Adaptive S-Norm**, và **1-frame** vs **Multi-frame Fusion (2–3 frames)**.
  - Tự động kiểm tra tiêu chí **Đạt/Không đạt KPI** (`Stranger-FAR < 0.2%`, `Wrong-Resident < 0.1%`, `TAR >= 90%`).

---

### Phase 2 — Nâng cấp Pipeline C++ & Hạ tầng Triển khai Zero-Touch cho Khách hàng

Mọi cải tiến trong Phase 2 đều độc lập với model (áp dụng được ngay cho model cũ lẫn mọi model mới trên A733 và RK3588).

#### `[MODIFY]` [`src/face_align.cpp`](../src/face_align.cpp) & `[NEW]` `tests/test_face_align.cpp`
- Thay `cv::estimateAffinePartial2D(..., cv::LMEDS)` bằng **biến đổi tương tự Umeyama L2 closed-form** (SVD 2×2 đúng chuẩn InsightFace `skimage.transform.SimilarityTransform`):
  - Khắc phục lỗi `LMEDS` đôi khi bỏ qua 1–2 điểm mốc mắt/miệng trên khuôn mặt cúi hoặc nghiêng dưới camera trần.
  - Giữ dự phòng ma trận đơn vị nếu 5 điểm suy biến; thêm unit test `tests/test_face_align.cpp` (đăng ký trong [`tests/run_tests.sh`](../tests/run_tests.sh) và [`tests/build_unit_wsl.sh`](../tests/build_unit_wsl.sh)).

#### `[MODIFY]` [`src/face_recog.h`](../src/face_recog.h) & [`src/face_recog.cpp`](../src/face_recog.cpp)
- Thêm hàm `extract_tta(const cv::Mat& aligned_bgr_112, std::vector<float>& emb_out, bool flip_tta)`:
  - Khi `flip_tta = true`: chạy `extract(face)` + `extract(hflip(face))`, cộng 2 vector L2-normalized và chuẩn hóa lại L2.
  - Mặc định **bật** khi đăng ký (`add_person`, `enroll_faces`, `reembed_residents`) để mỗi vector gallery ổn định hơn với độ bất đối xứng góc nghiêng; tùy chọn bật ở runtime qua `--recog-flip-tta`.

#### `[NEW]` `src/cohort_norm.h` & `src/cohort_norm.cpp` + `[NEW]` `tests/test_cohort_norm.cpp`
- Triển khai **Adaptive Symmetric Score Normalization (AS-Norm)** không cần cấu hình tay cho từng tòa nhà:
  - Nạp 1 tệp cohort công khai không PII đi kèm từng model (`model/face_recog/<model_id>.cohort.bin`, gồm $M = 500\text{–}1000$ vector đơn vị 512-D ≈ `1–2 MB`, tạo sẵn 1 lần duy nhất lúc convert model từ tập ảnh công khai chuẩn).
  - Với mỗi vector gallery $g_i$ (tính 1 lần khi nạp catalog vào RAM, tốn < 5 ms cho 500 cư dân) và vector truy vấn $q$:
    $$\mu_q, \sigma_q = \text{mean/std}(\text{top-}K\text{ cosine}(q, \mathcal{C})), \qquad \mu_{g_i}, \sigma_{g_i} = \text{mean/std}(\text{top-}K\text{ cosine}(g_i, \mathcal{C}))$$
    $$s_{\text{AS-Norm}}(q, g_i) = \frac{1}{2}\left(\frac{s - \mu_q}{\sigma_q} + \frac{s - \mu_{g_i}}{\sigma_{g_i}}\right)$$
  - **Lợi ích quyết định cho triển khai khách hàng:**
    - Triệt tiêu "hubness" (những khuôn mặt góc mờ/cúi dễ đạt điểm cao giả với mọi người) — nguyên nhân chính khiến Stranger-FAR vọt lên `25%` ở 104 cư dân.
    - Ngưỡng AS-Norm (ví dụ `z >= 3.5–4.0`) **gần như bất biến** khi tòa nhà có 50, 200 hay 500 cư dân → không cần kỹ thuật viên ngồi chỉnh tay `match_thr` cho từng công trình.
  - Dự phòng tương thích ngược hoàn toàn: nếu không có file `.cohort.bin`, `MatchEngine` chạy nguyên chế độ cosine + `match_margin` hiện tại.

#### `[MODIFY]` [`src/match_engine.h`](../src/match_engine.h), [`src/match_engine.cpp`](../src/match_engine.cpp), [`src/resident_self_enroll.h`](../src/resident_self_enroll.h), [`src/resident_self_enroll.cpp`](../src/resident_self_enroll.cpp)
- Tích hợp `CohortNorm` vào `MatchEngine::match_top2()` và `evaluate_for_self_enroll()`.
- Nâng cấp **Zero-Touch Auto Self-Enrollment** để khách hàng không cần mở People UI:
  - Chỉ tự thêm mẫu `source='cabin'` (tối đa `5–6` mẫu đa góc/cư dân) khi đồng thời thỏa:
    1. Track đã `latched` qua `TrackRecogAccumulator` (`confirm_hits >= 2`).
    2. `best_trusted_sim` (so với `id_photo`) và `as_norm_score` đều đạt ngưỡng chặt (khóa chặt vào gốc `id_photo` để chống trôi danh tính).
    3. `runner_up_margin` vượt ngưỡng chặt với mọi cư dân khác.
    4. **MỚI — Cohort Impostor Guard:** `max_cohort_sim` so với 500–1000 vector người lạ cố định phải thấp hơn ngưỡng an toàn (chặn ảnh mờ/nhiễu/góc quá xấu lọt vào gallery ngay cả khi tòa nhà chưa có dữ liệu People UI).
    5. `FaceQualityResult::accepted == true` và `quality >= 0.72` + `max_own_sim <= 0.82` (chỉ thêm góc mới chưa có).

#### `[MODIFY]` [`db/schema.sql`](../db/schema.sql), [`src/resident_db.h`](../src/resident_db.h), [`src/resident_db.cpp`](../src/resident_db.cpp), [`src/resident_enroll.h`](../src/resident_enroll.h), [`src/resident_enroll.cpp`](../src/resident_enroll.cpp)
- Nâng cấp `schema_version` 4 → 5 (tự migrate an toàn trên DB đang chạy):
  - Thêm cột `embeddings.model_id TEXT NOT NULL DEFAULT 'w600k_mbf_uint8_a733'` và bảng `model_meta(key TEXT PRIMARY KEY, value TEXT)`.
  - `ResidentDB::load_all_embeddings()` hỗ trợ lọc theo `active_model_id`; khi phát hiện `model_id` trong DB lệch với model `.nb`/`.rknn` đang nạp, ghi `LOG_ERROR("recog", ...)` rõ ràng thay vì khớp sai âm thầm.

#### `[MODIFY]` [`src/add_person.cpp`](../src/add_person.cpp) & [`deploy/face_core/enroll_bridge.js`](../deploy/face_core/enroll_bridge.js) & `[NEW]` `src/reembed_residents.cpp`
- **Cải thiện trải nghiệm khách hàng khi upload ảnh (`add_person` + `enroll_bridge.js`):**
  - Chạy `evaluate_face_quality()` ngay lúc đăng ký: kiểm tra độ phân giải tối thiểu (`>= 80 px`), độ nét (`sharpness`), góc mặt (`yaw/roll`), số lượng khuôn mặt (`multiple_faces` nếu ảnh tập thể không phân biệt rõ mặt chính).
  - Trả JSON kèm mã lý do cụ thể (`quality_warnings`, `rejected_images`, `avg_quality`) để web/app hướng dẫn khách chụp lại rõ ràng ngay lúc upload thay vì lưu vector rác vào DB.
  - Dùng Flip-TTA khi trích xuất embedding từ 1–3 ảnh khách upload.
- **Công cụ nâng cấp model OTA 1 lệnh — `reembed_residents` (`Makefile` target mới):**
  - Tự sao lưu `residents.db` (`residents.db.bak-<ts>`), đọc toàn bộ ảnh gốc trong `FACE_STORAGE_DIR` + `db/resident_cabin_faces/<rid>/`, trích lại embedding bằng model mới (SCRFD + Umeyama + Flip-TTA), kiểm tra không mất cư dân nào rồi thay thế atomic trong 1 transaction SQLite và cập nhật `model_id`.

---

### Phase 3 — Nâng cấp 3 Mô hình AI (P0 Face Recog → P1 Face Det → P2 Person/Animal Det)

#### 3A. P0 — Nâng cấp Backbone Face Recognition (Tác động lớn nhất)

- **`[NEW]` `tools/model_convert/` (chạy trên máy dev GPU + Acuity/Vivante & RKNN-Toolkit2):**
  - Bộ script chuyển đổi tái lập được cho 3 ứng viên pretrained hàng đầu trên camera CCTV góc trần:
    1. **`AdaFace IR-50` (WebFace12M / MS1MV3)** — thiết kế riêng thích nghi chất lượng ảnh kém/nhòe/góc khó (adaptive margin theo độ lớn vector), ứng viên số 1 cho camera góc trần thang máy.
    2. **`Glint360k R50` (InsightFace `glintr50` / `w600k_r50`)** — độ phân tách `1:N` cực cao trên 360k danh tính (giảm cực mạnh đuôi impostor khi gallery 100–500 người).
    3. **`w600k_mbf` bản INT16 / FP16** — điểm đối chiếu để đo chính xác tổn hao do lượng tử hóa UINT8 so với cải thiện từ kiến trúc R50.
  - **Lượng tử hóa:**
    - Trên **Orange Pi 4 Pro (A733 `.nb`)**: ưu tiên **INT16 / mixed-precision** (hoặc asymmetric uint8 hiệu chỉnh bằng tập calibration 500 ảnh kết hợp ảnh cabin không PII + ảnh chân dung đa ánh sáng). Do `recog` chỉ chạy **1–9 lần/chuyến đi**, ngân sách `15–30 ms/lần` hoàn toàn không làm nóng máy hay tụt FPS.
    - Trên **Orange Pi 5 Plus (RK3588 `.rknn`)**: xuất trực tiếp **FP16** (tổn hao lượng tử hóa ≈ 0%, ~15–20 ms trên 1 lõi NPU).
  - **`[NEW]` `tools/model_convert/verify_model_parity.py`:** tự kiểm tra tương đồng cosine giữa ONNX FP32 và `.nb`/`.rknn` trên 50 ảnh mẫu (bắt lỗi `BGR/RGB` và lỗi scale `mean/std` trước khi đưa lên board), đồng thời sinh luôn tệp `<model_id>.cohort.bin` (1.000 vector công khai) cho AS-Norm.
  - **Bước 3A.2 (Có điều kiện — chỉ làm nếu cần):** Sau khi chạy `eval_recog` + `benchmark_models.py` trên tập 145 người thật của cabin, nếu model pretrained tốt nhất **chưa đạt** `TAR >= 90% @ Stranger-FAR < 0.2%`, tiến hành fine-tune nhẹ (LoRA / mở khóa stage cuối với ArcFace/AdaFace loss + augmentation góc cúi 20–45°, ánh sáng gắt thang máy) trên tập `train_ids` và kiểm chứng nghiêm ngặt trên tập `val_ids` (người chưa từng thấy lúc train) để bảo đảm không bị overfit vào 1 tòa nhà.

#### 3B. P1 — Giảm Tỷ lệ `unidentified` (`54.6%`) bằng Face Detection 2 Giai đoạn

- **`[MODIFY]` [`src/main.cpp`](../src/main.cpp), [`src/scrfd_post.h`](../src/scrfd_post.h), [`src/scrfd_post.cpp`](../src/scrfd_post.cpp):**
  - **Person-ROI Two-Stage Face Detection** (không cần đổi model trên A733, tăng ngay độ nét mặt lên `2–4×`):
    - Khi một track ByteTrack đang ở trạng thái `unresolved` (chưa chốt danh tính) và chạy SCRFD toàn khung `640×640` không bắt được mặt hoặc mặt quá nhỏ (`min_dim < 80 px`):
    - Cắt vùng **55% phía trên của bounding box người** (có nới biên `15%`) từ **khung gốc `1920×1080`**, chạy SCRFD trên vùng cắt đó rồi ánh xạ tọa độ bbox + 5 mốc về lại khung `1920×1080`.
    - **Bảo vệ nhiệt độ trên A733:** giới hạn tối đa **1–2 ROI/khung** và giãn cách tối thiểu `250 ms/track` (bật cấu hình qua `--face-roi-crop 0|1`, mặc định `1`).
  - Convert & đo A/B **`SCRFD-10G-BNKPS`** (chính cho RK3588; đo thử latency trên A733 để quyết định có thay `2.5G` hay giữ `2.5G + Person-ROI`).

#### 3C. P2 — Nâng cấp Person & Animal Detection (`YOLOv5s` → `YOLO11s`)

- **`[MODIFY]` [`src/yolo_post.h`](../src/yolo_post.h), [`src/yolo_post.cpp`](../src/yolo_post.cpp), [`tests/test_yolo_post.cpp`](../tests/test_yolo_post.cpp):**
  - Nâng cấp `YoloDecoder::init()` tự nhận diện dạng đầu ra tensor:
    - **Format A (hiện tại):** 3 tensor YOLOv5 anchor-based `[W, H, 85, 3]`.
    - **Format B (mới):** đầu ra anchor-free DFL của **YOLO11s / YOLOv8s** (cả dạng gộp `[1, 84, 8400]` lẫn dạng tách 6 tensor reg+cls của Acuity/RKNN, giải mã class `0 = person`, `15 = cat`, `16 = dog`).
  - Kích hoạt và đo A/B ngay file **`model/person_det/yolo11s_uint8_a733.nb`** (đã có sẵn trên máy) so với `yolov5s_rt_uint8_a733.nb`:
    - Đo latency p50/p95 + nhiệt độ CPU trên A733 qua `probe_models` và 1 ngày shadow log.
    - Đo cải thiện độ ổn định box khi đông người (Line v2 Occupancy), tư thế nằm/ngồi (SOS-2 Fall Detection), và độ chính xác chó/mèo (SOS-1 Pet Alone).
    - Chỉ chuyển mặc định `FACE_PERSON_MODEL` trên A733 sang `yolo11s` nếu latency + nhiệt độ đạt ngưỡng (`< 70°C`); trên Orange Pi 5 Plus (`RK3588`), mặc định dùng `YOLO11s` ngay.

---

### Phase 4 — Kiến trúc Đa Nền tảng (`InferenceBackend`: VIPLite A733 + RKNN Orange Pi 5 Plus)

Mục tiêu: Giữ **100% logic nghiệp vụ dùng chung** giữa Orange Pi 4 Pro (`A733`) và Orange Pi 5 Plus (`RK3588`), biên dịch bằng cờ `make BACKEND=viplite` hoặc `make BACKEND=rknn`.

#### `[NEW]` `src/inference_backend.h`, `src/backend_viplite.cpp`, `src/backend_rknn.cpp`
- Giao diện tối giản, không làm lộ kiểu SDK ra ngoài:
  ```cpp
  enum class NpuCoreMask : uint8_t { Auto = 0, Core0 = 1, Core1 = 2, Core2 = 4, All = 7 };

  struct TensorDesc {
      std::string name;
      std::vector<int> dims;
      size_t elements = 0;
  };

  class NpuSession {
  public:
      virtual ~NpuSession() = default;
      virtual bool load(const std::string& model_path, NpuCoreMask core_mask = NpuCoreMask::Auto) = 0;
      virtual bool run(const uint8_t* input_data, size_t input_bytes) = 0;
      virtual int output_count() const = 0;
      virtual TensorDesc output_desc(int idx) const = 0;
      virtual const float* output_float(int idx) const = 0;
  };
  std::unique_ptr<NpuSession> create_npu_session();
  ```
- `backend_viplite.cpp`: bọc `awnn_init/create/run` hiện tại (giữ nguyên thứ tự nạp `recog -> SCRFD -> YOLO` trên 1 lõi NPU A733).
- `backend_rknn.cpp`: bọc `librknnrt` (`rknn_init`, `rknn_set_core_mask`, `rknn_inputs_set` hỗ trợ UINT8 zero-copy, `rknn_outputs_get` với `want_float = 1` cho cả model FP16 và INT8/INT16).

#### `[MODIFY]` [`src/face_recog.h`](../src/face_recog.h), [`src/face_recog.cpp`](../src/face_recog.cpp), [`src/scrfd_post.h`](../src/scrfd_post.h), [`src/scrfd_post.cpp`](../src/scrfd_post.cpp), [`src/yolo_post.h`](../src/yolo_post.h), [`src/yolo_post.cpp`](../src/yolo_post.cpp), [`src/main.cpp`](../src/main.cpp), [`Makefile`](../Makefile)
- Chuyển `FaceRecognizer`, `ScrfdDecoder`, `YoloDecoder`, `add_person`, `enroll_faces`, `reembed_residents`, `eval_recog` dùng `NpuSession` thay vì gọi thẳng `Awnn_Context_t*`.
- Trên Orange Pi 5 Plus (`BACKEND=rknn`):
  - Hỗ trợ tùy chọn `--npu-core auto|0|1|2|all` để chạy độc lập **1–3 tiến trình `face_recog_app`** (mỗi cabin gắn 1 lõi NPU hoặc dùng chung `auto`), chạy **FP16 FaceRecog + SCRFD-10G + YOLO11s** mượt `25 FPS/cabin`.
  - Tùy chọn tăng tốc tiền xử lý crop/resize bằng **librga** (`USE_RGA=1`) trên RK3588.
  - Thêm `scripts/docker_build_rk3588.sh` (và `.ps1`) để cross-build arm64 RKNN trên máy dev tương tự quy trình A733 hiện tại.

---

## Kế hoạch Kiểm chứng (Verification Plan)

### Kiểm thử tự động (chạy trên máy dev — WSL / Docker, KHÔNG build C++ trên Orange Pi)
- **Unit test C++ mới & cập nhật** (đăng ký đầy đủ vào [`tests/run_tests.sh`](../tests/run_tests.sh) và [`tests/build_unit_wsl.sh`](../tests/build_unit_wsl.sh)):
  - `test_face_align.cpp`: kiểm chứng Umeyama alignment chính xác trên mặt thẳng, mặt xoay 25°, mặt cúi và fallback khi mốc suy biến.
  - `test_cohort_norm.cpp`: kiểm chứng AS-Norm giảm điểm false-accept của mẫu "hub", ổn định ngưỡng khi gallery mở rộng, và fallback sạch khi thiếu file cohort.
  - `test_resident_self_enroll.cpp` & `test_resident_db.cpp`: kiểm chứng Cohort Impostor Guard, migration schema v4 → v5 (`model_id`), và lọc lệch `model_id`.
  - `test_yolo_post.cpp`: kiểm chứng giải mã cả YOLOv5 anchor-based lẫn YOLO11s/v8s anchor-free DFL cho `person`, `cat`, `dog`.
  - Chạy:
    ```bash
    bash tests/build_unit_wsl.sh run
    # hoặc trong Docker arm64 dev machine:
    bash tests/run_tests.sh
    ```
- **Unit test Python & Shell:**
  ```bash
  python3 -m unittest tests/test_people_ui.py -v
  bash tests/test_env_face_cabin.sh
  ```

### Cổng duyệt A/B Model & Thực nghiệm Cabin (Go / No-Go trước khi bàn giao khách hàng)
1. **Parity Gate (máy dev):** `verify_model_parity.py` xác nhận tương đồng cosine giữa ONNX gốc và `.nb` / `.rknn` đạt `≥ 0.985` (FP16/INT16) hoặc `≥ 0.96` (UINT8) — đảm bảo không lệch kênh `BGR/RGB` hay `mean/std`.
2. **Accuracy Gate (tập benchmark vàng 145 người thật):** chạy `eval_recog` trên board thật + `benchmark_models.py`:
   - `Stranger-FAR < 0.2%` ở kịch bản 1:N (`104` cư dân hiện tại và mô phỏng `500` cư dân).
   - `Wrong-Resident < 0.1%`.
   - `TAR ≥ 90%` (đa khung hình) ngay cả ở kịch bản **chỉ có `id_photo` (Day-1 customer)**.
3. **Thermal & FPS Soak Test (24 giờ trên Orange Pi 4 Pro / 5 Plus):**
   - `cpu_temp < 70°C` ổn định trên Orange Pi 4 Pro, `FPS ≥ 15–20`, `RSS < 300 MB/cabin`, không tăng lỗi `write_error` hay drop queue.
4. **Zero-Touch Migration Test:** chạy `reembed_residents` trên bản copy của `db/residents.db` (104 cư dân), xác nhận `100%` cư dân có ảnh được re-embed sạch với `model_id` mới, không mất thông tin tầng/role/tên, rồi chạy thử `add_person --json` với ảnh mờ/nhỏ/nhiều mặt để xác nhận trả đúng mã lỗi chất lượng cho web/app.
