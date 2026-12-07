# Requirements: SOS-2 phát hiện té ngã theo chuyến đi (sos2-fall-detection)

> **ĐÃ ĐỔI theo quyết định anh Sỹ 07/12/2026 10:32.** Định nghĩa cũ ("rơi nhanh → tư thế thấp → bất động N s", spec SC Analyst `03_spec_SOS2_phat_hien_te_nga.md` và brief SC Research A.2–A.7) **không còn hiệu lực**. Quyết định của anh Sỹ: "Phát hiện té ngã đảm bảo rằng người ở trong cabin > 1 chuyến. Nghĩa là từ lúc Cabin nhận người và di chuyển đến tầng đích và thang dừng lại lâu mà vẫn còn người đang nằm, ngồi thì sẽ báo té ngã". Các phần mã của luật cũ không còn dùng đã được xoá (ứng viên rơi nhanh, đồng hồ bất động, cooldown, tăng tần suất YOLO khi nghi rơi `set_detect_boost_interval_ms`).

Nguồn khác: test plan SC QA (mục 8), báo cáo review nhánh của SC QA 07/12. Phạm vi W6: phát hiện → sự kiện nội bộ. **Không** gồm định dạng và gọi IoT Core. Hướng Q1 (ngoài phạm vi): pose model trên NPU A733.

Mọi ngưỡng là **đề xuất chưa được anh Sỹ chốt và chưa hiệu chỉnh trên camera cabin**. Chúng nằm trong `config/fall_detection.json` (`--fall-config`, `version: 2`), không hard-code. `stop_hold_s` mặc định 30 s, quét 20–60 s bằng `--fall-stop-hold-s` / `FACE_FALL_STOP_HOLD_S`.

## FALL-R1: Chuyến đi (tín hiệu thang)
1. Tín hiệu: thanh ghi trạng thái thang 8480 (`ElevatorReg::STATUS`), `running = running || up || down`, nhận qua Socket.IO (`--iot-ws`). Tín hiệu chỉ hợp lệ khi socket đang kết nối, đã nhận 8480 và **chính giá trị 8480 đó** không cũ hơn `signal_max_age_s` (10 s). Giá trị 8480 gắn với **phiên Socket.IO** nhận được nó: gói của phiên cũ bị bỏ, và sau khi kết nối lại (phiên mới) giá trị cũ không còn dùng được dù vòng lặp có kịp thấy `connected()==false` hay không (QA vòng 3). Tuổi tính theo lần cuối nhận **8480** của slave chính (`CabinStatusSignal`, `src/cabin_signal.*`), không theo tin nhắn thanh ghi bất kỳ: các thanh ghi tầng/cửa (8465, 8471, 8472...) đến liên tục và không được làm mới một giá trị 8480 cũ (QA tái kiểm 07/12).
   - Chế độ chỉ-fall (có `--person-model` và `--iot-ws`, không nhận diện mặt): `main` tự tạo một client Socket.IO chỉ-đăng-ký-thanh-ghi, không phụ thuộc nhánh recognition/resident. Không có client thì log WARN đúng thực tế và không báo.
2. Một **chuyến** là một hoặc nhiều đoạn chạy liên tiếp, cách nhau bởi các lần dừng ngắn hơn `stop_hold_s`, tổng thời gian chạy ≥ `min_run_s` (3 s) mà ứng dụng **đã chứng kiến**. Chạy ngắn hơn: bỏ (`trips_discarded`).
3. Khi thang dừng, đồng hồ dừng bắt đầu. Khi dừng liên tục ≥ `stop_hold_s` thì chuyến kết thúc và bắt đầu giai đoạn quyết định (FALL-R3).
4. **Không có tín hiệu thanh ghi, tín hiệu cũ, mất kết nối, hoặc chuyến không được chứng kiến (ứng dụng khởi động khi thang đã dừng) ⇒ không báo.** Mất tín hiệu giữa chuyến xoá chuyến (`signal_lost`); không báo cho tới chuyến mới.
5. `update()` được gọi **mỗi vòng lặp chính**, kể cả vòng không có khung hình và vòng scheduler Idle (khi đó `tracks = nullptr`). Đồng hồ chuyến, đồng hồ dừng và bộ đếm kết thúc sự kiện chạy theo thời gian, không theo số khung YOLO. Vòng lặp luôn có một hạn chờ cho fall (≤ 500 ms, `kFallTickMs`), nên khi camera mất hẳn mà không có resident DB/occupancy thì đồng hồ vẫn chạy (trước đây `wait_ms = -1` chờ khung vô hạn).

## FALL-R2: Người trên cabin và tư thế
1. Bộ nhớ theo track chỉ giữ mẫu **thật** (`Tracked && !predicted_only`). View Lost/predicted của id chưa có bộ nhớ bị bỏ qua. Tối đa `max_tracks` (16) track, mỗi track ≤ `max_samples` (64) mẫu chiều cao "đứng".
2. Track được tính là **có mặt trong chuyến** khi được thấy thật ≥ `min_onboard_run_s` (3 s) trong lúc thang chạy. Chỉ phần thời gian nằm **trong đoạn chạy hiện tại** được cộng (từ lần thấy trước hoặc từ lúc thang bắt đầu chạy, lấy mốc muộn hơn): thời gian thang đứng yên trước khi chạy không được tính (QA tái kiểm 07/12). Người lên sau khi thang đã dừng thì không thuộc chuyến.
3. Tư thế tính theo chiều cao đứng `h_ref` của chính track (trung vị mẫu đứng, `ar < ar_stand_max` 0,8, ≥ `min_ref_samples` 5 mẫu; camera chéo từ trần nên không dùng ngưỡng pixel tuyệt đối):
   - **Nằm**: `w/h ≥ lie_ar_min` (0,9). Không cần baseline.
   - **Ngồi/thấp**: `h/h_ref ≤ sit_h_ratio` (0,75). **Cần baseline đứng**: người chưa từng đứng (xe lăn, trẻ em, ngồi sẵn từ đầu) chỉ có thể bị tính là nằm.
   - **Đứng**: `h/h_ref ≥ recover_h_min` (0,85) và `ar < ar_stand_max`.
   - Giữa hai ngưỡng: không phải thấp, không phải đứng. Box chạm mép trên/dưới (≤ `edge_margin` 2%): tư thế không xác định.
4. Hai box chồng nhau IoU > `overlap_iou` (0,5): mơ hồ, **thời gian thấp bắt đầu lại** (không tính chồng box là bất động). Log `ambiguous` một lần cho mỗi lần chồng.

## FALL-R3: Quyết định sau khi thang dừng
Sau khi thang đã dừng ≥ `stop_hold_s` sau một chuyến, mỗi vòng lặp xét từng track có mặt trong chuyến:
1. **Báo** chỉ khi **mẫu thật mới nhất của track chính là nằm/ngồi** (mẫu Mid/Unknown tại điểm quyết định chặn Start cho tới khi có mẫu thấp thật mới; QA vòng 3) và tư thế thấp liên tục ≥ `low_hold_s` (5 s; ngắt quãng < `low_gap_s` 2 s không tính là ngắt), **và** có bằng chứng mới: mẫu thấp thật cuối cùng không cũ hơn `evidence_max_age_ms` (**1000 ms**, lớn hơn nhịp YOLO chậm nhất khi có người là 500 ms; đổi từ 3000 ms sau QA tái kiểm: track mất 1,2 s trước điểm quyết định **không** được Start), tỉ lệ mẫu thật trong giai đoạn thấp ≥ `min_real_ratio` (0,5), và sau mẫu thấp đó không có mẫu đứng.
2. Nếu có giai đoạn thấp đủ dài nhưng bằng chứng cũ hoặc phần lớn là dự đoán: chỉ log `suspected_not_visible`, **không** báo.
3. Người **chỉ đứng** sau khi dừng: log một lần `post_trip_standing` (cấu hình `log_post_trip_standing`), **không** báo.
4. **Không bao giờ báo khi thang đang chạy.**
5. Mỗi lần dừng sau chuyến chỉ có **một** cảnh báo (kể cả nhiều người nằm). Chuyến sau có thể báo lại.

## FALL-R4: Sự kiện
1. Báo: `LOG_WARN("fall", "confirmed track=%d cabin=%d stop_ms=%d low_ms=%d onboard_ms=%d")` và `SosEvent{Fall, Start, cabin_id, track_id, ts_ms}`.
2. `End` khi: thang chạy lại; người đứng lại `recover_hold_s` (2 s) tính bằng **tổng các khoảng giữa các mẫu đứng liên tiếp cách nhau ≤ `recover_max_gap_ms` (600 ms)**. Thời gian không có khung hình (mất camera, mất track) không được cộng và làm đồng hồ làm lại (QA vòng 3: trước đây khoảng trống 1,6 s vẫn được tính). Mẫu thật cuối phải là mẫu đứng còn mới, nên một mẫu đứng rồi mất hình không đóng cảnh báo; track rời qua cửa (`OccupancyEvent::Exit` → `on_track_exit`); hoặc track vắng quá `end_missing_s` (60 s). Mất tín hiệu thanh ghi **không** kết thúc sự kiện đang mở.
3. Bộ nhớ của track vắng được giữ `lost_hold_s` (10 s). Track id mới trong bán kính `handoff_radius × h_ref` (0,5), trong `handoff_ms` (2000 ms; `lost_hold_s` nếu đang có giai đoạn thấp hoặc đang mở sự kiện) **kế thừa** bộ nhớ, kể cả khi id cũ vẫn xuất hiện ở dạng Lost/predicted **trong cùng khung hình**.
4. Không lưu ảnh. Log `start ... recording=<0|1>`. **Chưa làm** ghi tên segment `.avi`: `EventVideoRecorder` không có accessor tên segment.
5. Hàng đợi `fall_events` (bounded 32, drop-oldest) có consumer: `main` gọi `drain()` mỗi vòng lặp và log `event queue pushed/delivered/dropped/pending` mỗi 60 s khi có thay đổi. Gửi lên IoT Core vẫn ngoài phạm vi W6.

## FALL-R5: Cấu hình, hiệu năng
1. `--fall-enable 0|1`, `--fall-config PATH`, `--fall-stop-hold-s F` (1–600); `env.sh`: `FACE_FALL_CONFIG`, `FACE_FALL_ENABLE`, `FACE_FALL_STOP_HOLD_S`. Áp dụng sau restart. Config `version` phải là 2; version 1 (luật cũ) bị từ chối, khoá của luật cũ bị bỏ qua.
2. Bộ phân tích thuần, đồng bộ, không I/O ngoài log. Đo trên x86 (WSL, không tối ưu): ≈ 29 µs mỗi vòng với 14 người; **chưa có bằng chứng trên A55** (mục tiêu ≤ 0,5 ms).
3. `min_sample_interval_ms` (0 mặc định; replay 15 fps dùng `config/fall_detection_replay.json` = 200) giới hạn tần suất lấy mẫu box; đồng hồ chuyến/dừng không bị ảnh hưởng.

## Giới hạn đã biết
- Thang phải báo trạng thái qua thanh ghi 8480. Không có tín hiệu thì không báo (chủ ý).
- Người lên cabin lúc thang đã dừng rồi nằm/ngồi không thuộc "chuyến", không báo.
- Người ngồi xuống chỉ sau khi thang đã dừng quá `stop_hold_s` vẫn bị báo nếu họ có mặt trong chuyến và thấp ≥ `low_hold_s` (đề xuất; chưa có quyết định của anh Sỹ về trường hợp này).
- Bị che > `lost_hold_s` rồi xuất hiện lại là track mới, mất thông tin "có mặt trong chuyến" (thiên về không báo).
- Ngồi bệt dài, trẻ em, phản chiếu inox, ngã về phía camera: chưa có dữ liệu.

## Chưa có bằng chứng
Toàn bộ chạy trên dữ liệu tổng hợp (test đơn vị). AC-F1..F6 (dàn dựng, replay, soak, hiệu năng) chưa chạy: không có clip dàn dựng và board (100.89.0.72) hiện không vào được. Chưa kiểm chứng thanh ghi 8480 `running/up/down` trên board thật. Toàn bộ ngưỡng là giả thuyết, gồm cả `stop_hold_s = 30`.
