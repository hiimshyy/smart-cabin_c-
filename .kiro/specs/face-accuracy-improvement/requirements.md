# Yêu cầu — Cải thiện Độ chính xác Nhận diện Khuôn mặt (`face-accuracy-improvement`)

## 1. Bối cảnh & Bài toán

Hệ thống Smart Cabin đang sử dụng model `w600k_mbf_uint8_a733.nb` (MobileFaceNet 2.7 MB UINT8) chạy trên NPU Allwinner A733. Dữ liệu đăng ký cư dân (`id_photo`) được chụp trực diện bằng điện thoại trong khi ảnh nhận diện thực tế đến từ camera gắn trần cabin góc chéo, gây ra độ lệch miền (**domain shift**) lớn.

Người dùng đã phân loại và xác nhận thủ công trên People UI một tập dữ liệu ground-truth chất lượng cao (mốc `2026-12-03`):
- **92 cụm người đã xác nhận (`verified = 1`)**: `324` visitor, `576` lượt đi, `541` vector (`53` người ≥ 5 lượt, `17` người ≥ 10 lượt), `39,692` cặp `cannot_link`, `80` ảnh PNG lossless mới.
- **10/14 cư dân đang hoạt động** đã được liên kết với cụm `verified = 1`, nhưng `db/residents.db` mới chỉ có **1 mẫu `source='cabin'`** (9 cư dân còn lại mới chỉ có `id_photo`).

### Mốc đo đạc Baseline (`2026-12-03`, held-out trên 10 cư dân liên kết + 508 mẫu người lạ `verified`)

| Cấu hình thử nghiệm | `thr = 0.35` | `thr = 0.40` | `thr = 0.45` | `thr = 0.50` |
|---|---|---|---|---|
| **Baseline hiện tại (`id_photo` only)** | TAR `38.1%` / FAR `0.00%` | TAR `23.8%` / FAR `0.00%` | TAR `19.0%` / FAR `0.00%` | TAR `14.3%` / FAR `0.00%` |
| **+ ≤5 mẫu `cabin` (chưa lọc Impostor)** | TAR `71.4%` / FAR `3.54%` | TAR `61.9%` / FAR `0.79%` | TAR `42.9%` / FAR `0.00%` | TAR `28.6%` / FAR `0.00%` |
| **+ mẫu `cabin` + gộp 3 frame (fusion)** | TAR `72.7%` / FAR `7.92%` | TAR `63.6%` / FAR `1.98%` | TAR `54.5%` / FAR `0.50%` | TAR `54.5%` / FAR `0.00%` |

*(Ghi chú: FAR ở bảng trên là **Stranger-FAR** — tỷ lệ người lạ vượt ngưỡng nhận nhầm thành cư dân; tỷ lệ nhận nhầm giữa 2 cư dân với nhau `wrong_res = 0` trên mọi mức.)*

---

## 2. Quyết định Sản phẩm Đã Chốt (`2026-12-03`)

1. **Lộ trình triển khai theo 2 đợt**:
   - **Đợt 1 (triển khai ngay)**: **Phase 1** (Nạp mẫu cabin có Impostor Guard + benchmark cư dân + chỉnh tham số tự học) + **Phase 2** (C++ Multi-frame Track Embedding Fusion + Top-2 Margin Gate + sửa lỗi 1-frame latch).
   - **Giai đoạn giám sát thực tế**: chạy ổn định **~1 tuần** trên cabin thật, ghi nhận số liệu thực tế rồi cập nhật spec này để quyết định kích hoạt **Phase 3** (Export Dataset + A/B Benchmark trên NPU A733) và **Phase 4** (nâng cấp backbone `w600k_r50` / `AdaFace` / `INT16` và/hoặc fine-tune domain).
2. **Ưu tiên độ nhạy cho cư dân (Sensitivity-first trong giai đoạn domain-shift)**:
   - Chọn vùng hoạt động mục tiêu **`match_thr ≈ 0.40–0.42`** kết hợp **`match_margin = 0.06`** (tự bỏ qua margin khi `best_sim >= match_thr + 0.12`), đồng thời dựa vào **Impostor Guard** + **Multi-frame Fusion** + **2-hit latch** để giữ Stranger-FAR ở mức rất thấp (`< 0.5%`).
3. **Hạ tầng Phase 4**: Đã có sẵn máy PC/server cài Acuity/Vivante toolkit để convert ONNX sang `.nb` cho Allwinner A733 khi bước vào Phase 4.

---

## 3. Yêu cầu Chức năng & Phi chức năng

### R1 — Nạp Mẫu Cabin An toàn có Impostor Guard (Phase 1)
- **R1.1**: Mọi mẫu `source='cabin'` được đưa vào `db/residents.db` qua People UI phải đi qua **Impostor Guard**:
  - Loại ứng viên có cosine với bất kỳ **cư dân khác** `>= max_other_res_sim` (mặc định `0.38`).
  - Loại ứng viên có cosine với bất kỳ **người lạ đã xác nhận (`verified = 1`, không liên kết cư dân đích)** trong `db/people_labels.db` `>= max_stranger_sim` (mặc định `0.42`).
  - Giữ nguyên cổng đa dạng (diversity gate `<= 0.82`) và không bao giờ sửa/xóa mẫu `source IN ('id_photo', 'admin')`.
- **R1.2**: Hỗ trợ đồng bộ hàng loạt (`dry_run` xem trước + thực thi) cho toàn bộ cư dân đã liên kết `verified = 1` ngay trên tab **Cư dân (`residents.db`)** của People UI.
- **R1.3**: Bổ sung bảng **Resident Identification Benchmark** trong tab **Benchmark FAR/FRR** so sánh trực tiếp `id_photo` hiện tại so với `id_photo + cabin` trên tập 92+ người đã xác nhận (báo `TAR`, `Wrong-Resident`, `Stranger-FAR`).
- **R1.4**: Điều chỉnh `ResidentSelfEnrollConfig::min_trusted_sim` từ `0.55f` xuống `0.45f` để cơ chế tự học cabin thực sự hoạt động trong điều kiện góc nghiêng, trong khi vẫn giữ chặt `min_runner_up_margin = 0.15f` và `min_quality = 0.75f`.

### R2 — Pipeline Nhận diện C++ Đa khung hình & Chống Latch 1 Frame (Phase 2)
- **R2.1 (Multi-frame Embedding Fusion)**: Tích lũy tối đa `K = 5` vector chất lượng đạt chuẩn (`fq.accepted == true`) cho mỗi `track_id`, tính vector đại diện trung bình có trọng số chất lượng (L2-normalized) trước khi đối khớp `MatchEngine`.
- **R2.2 (Runner-up Margin Gate)**: Chuyển `src/main.cpp` từ `match_engine.match(...)` sang `match_engine.match_top2(...)`, kiểm tra `best_sim - runner_up_sim >= match_margin` (mặc định `0.06f`, bỏ qua kiểm tra khi `best_sim >= match_thr + 0.12f` hoặc DB chỉ có 1 cư dân). Hỗ trợ ghi đè qua CLI `--match-margin`.
- **R2.3 (Sửa 1-frame Latch)**: Không chốt cứng `track.identity.latched = true` ngay ở lần nhận diện đầu tiên. Chỉ chốt `latched = true` khi cùng một `resident_id` khớp liên tiếp **≥ 2 lần chạy `recog` độc lập** (`min_confirm_hits = 2`, khoảng cách tối thiểu giữa 2 mẫu `>= 150ms`), hoặc khi `samples >= 2` với vector hợp nhất đạt ngưỡng + margin. Trong lúc track chưa latch nhưng đã có ứng viên (`tentative`), rút ngắn khoảng retry (`~180ms`) để xác nhận nhanh trong ~0.4–0.6s.
- **R2.4 (Non-blocking & No PII)**: Toàn bộ logic Phase 2 chạy hoàn toàn trong RAM trên luồng chính (< 0.1 ms/frame), không I/O, không log PII (chỉ log `resident_id`, `track_id`, `sim`, `margin`, `fused_n`).

### R3 — Xuất Dữ liệu Chuẩn & NPU Model A/B Benchmark (Phase 3 — sau giám sát 1 tuần)
- **R3.1**: Script xuất tập dữ liệu không PII (`person_XXXX/`) + `manifest.json` + `pairs_eval.json` (gồm các cặp hard-negative từ `cannot_link`).
- **R3.2**: Binary C++ `eval_recog` chạy đúng pipeline `SCRFD → align_face_112 → FaceRecognizer` trên NPU A733 để so sánh A/B các file `.nb` (TAR@FAR, EER, latency p50/p95).

### R4 — Nâng cấp Model / Quantization & Domain Fine-Tuning (Phase 4 — sau Phase 3)
- **R4.1**: Chuyển đổi & đánh giá `w600k_r50` / `glint360k_r50` / `AdaFace IR-50` và/hoặc lượng tử hóa `INT16/BF16` bằng bộ Acuity/Vivante trên PC/server.
- **R4.2**: Thử nghiệm Domain Adaptation / Fine-tuning bằng tập ảnh PNG 512px đã thu thập khi đủ mật độ (~150–250 người).
