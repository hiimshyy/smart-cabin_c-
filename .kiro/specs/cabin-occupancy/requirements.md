# Requirements Document

## Introduction

Spec này mô tả tính năng **Đếm người trong cabin bằng Counting Zone**.

Camera cabin có góc nhìn hạn chế và góc chết, không bao phủ toàn bộ cabin. Không thể dùng tổng số người detect trong một frame làm số người hiện tại. Thay vào đó, hệ thống đếm từng người khi họ đi qua vùng cửa thang máy.

## Glossary

- **Counting zone:** polygon trên ảnh camera, đặt tại vùng cửa thang máy, dùng để phát hiện người đi vào hoặc ra khỏi cabin.
- **Person track:** người được tracker gán một `track.id` và theo dõi qua nhiều frame.
- **Điểm tham chiếu (điểm chân):** điểm bottom-center của bbox person track.
- **Hướng vào cabin:** hướng từ phía ngoài vào phía trong cabin, cấu hình cùng polygon; hai thứ này chia không gian thành phía ngoài, trong zone và phía trong cabin.
- **Displacement:** quãng dịch chuyển của điểm chân theo hướng vào cabin, tính theo tọa độ chuẩn hóa. Crossing chỉ hợp lệ khi đạt ngưỡng cấu hình.
- **Entry / Exit:** crossing hợp lệ ngoài → zone → trong cabin (tăng count) / trong cabin → zone → ngoài (giảm count).
- **Aborted crossing:** track vào zone rồi quay lại cùng phía ban đầu.
- **Occupancy:** số người hiện tại trong cabin (`count`) cùng mức tin cậy (`confidence`).
- **`Certain` / `Uncertain`:** giá trị của `confidence`. `Uncertain` nghĩa là `count` có thể đã lệch so với thực tế.
- **Prediction-only:** track trong frame hiện tại chỉ có vị trí dự đoán của tracker, không có detection quan sát được.
- **Track-ID churn:** tracker đổi ID của cùng một người (ID cũ biến mất, ID mới xuất hiện ở gần).
- **Ghost state:** state giữ lại trong thời gian ngắn cho track vừa mất, để một ID mới ở gần có thể kế thừa thay vì bị đếm lại.
- **Door degraded:** door scheduler báo trạng thái `Degraded`; khi đó tracking được coi là không tin cậy.
- **Reconcile:** đặt lại `count` từ một nguồn bên ngoài và đưa `confidence` về `Certain`.
- **Generation:** số tăng dần mỗi lần state occupancy được cập nhật.

## Requirements

### Requirement 1: Counting zone

**User Story:** Là kỹ sư lắp đặt, tôi muốn cấu hình counting zone cho từng camera trong một file JSON riêng, để đặt zone đúng vùng cửa thang máy mà không cần build lại app.

#### Acceptance Criteria

1. Cấu hình vùng đếm là polygon trên một file JSON riêng cho từng camera.
2. File JSON có version, lưu tọa độ chuẩn hóa `[0,1]` cùng kích thước frame gốc (`reference_width/height`). Runtime chuyển sang pixel.
3. Validate khi load: version hợp lệ, polygon ≥ 3 điểm, tọa độ trong `[0,1]`, hướng vào cabin hợp lệ.
4. Ghi file config an toàn: không ghi đè file hợp lệ nếu lưu thất bại.

### Requirement 2: Đếm event-based

**User Story:** Là người vận hành, tôi muốn hệ thống đếm từng người khi họ đi qua vùng cửa thang máy, để count không phụ thuộc vào số người camera nhìn thấy trong một frame.

#### Acceptance Criteria

1. Dùng điểm dưới chân (bottom-center bbox) của mỗi person track làm điểm tham chiếu.
2. Phát hiện entry khi track đi từ ngoài → trong zone → vào trong cabin đủ displacement.
3. Phát hiện exit khi track đi từ trong cabin → trong zone → ra ngoài.
4. Không đếm khi track vào zone rồi lùi lại cùng phía (aborted crossing).
5. Không dùng door register `8472-2` để chứng minh cabin trống.

### Requirement 3: Chống drift và xử lý bất định

**User Story:** Là người vận hành, tôi muốn count không tự reset và được đánh dấu `Uncertain` khi tracking không tin cậy, để biết khi nào count có thể đã lệch so với thực tế.

#### Acceptance Criteria

1. Không tự reset occupancy khi mất track, timeout, hay cửa đóng. **(Sửa W6, 07/12/2026: ngoại lệ duy nhất là OCC-R8 bên dưới, tự về 0 khi cabin trống theo hình ảnh. Chờ anh Sỹ duyệt D1.)**
2. Giữ occupancy cuối cùng; đánh dấu `Uncertain` khi RTSP outage, tracking chỉ còn prediction, track lost trong zone, track ID churn không rõ, hoặc crossing bị abort.
3. `Certain` trở lại khi có entry/exit validated hoặc reconcile.
4. Xử lý track-ID churn bằng ghost state ngắn hạn để tránh double count.

### Requirement 4: Persistence

**User Story:** Là người vận hành, tôi muốn occupancy được lưu xuống đĩa, để khởi động lại app không làm mất count.

#### Acceptance Criteria

1. Lưu occupancy (`count`, `confidence`, `generation`, `saved_at_ms`) ra file JSON nhỏ.
2. Ghi atomic (temp → fsync → rename).
3. Khởi động lại app phải phục hồi occupancy; nếu không có file hoặc file corrupt thì `count=0, confidence=Uncertain` và log warning.

### Requirement 5: Tích hợp

**User Story:** Là người vận hành, tôi muốn cấu hình đường dẫn occupancy qua CLI và `env.sh`, xem occupancy trên HUD và log, và có API reconcile cho nguồn bên ngoài, để triển khai, theo dõi và hiệu chỉnh count giống các tính năng hiện có.

#### Acceptance Criteria

1. CLI `--occupancy-config PATH` và `--occupancy-state PATH`.
2. `env.sh` tạo đường dẫn mặc định theo `FACE_CABIN_ID`.
3. Hiển thị occupancy trên preview HUD và log `sys` metrics.
4. Cung cấp API `reconcile(count)` / `reconcile_empty()` cho nguồn bên ngoài trong tương lai.

### Requirement 6: Tests

**User Story:** Là developer, tôi muốn có test cho config, persistence và các tình huống đếm, để phát hiện regression trước khi deploy.

#### Acceptance Criteria

1. Load/save/validate config.
2. Persistence corruption và failed-save không clobber.
3. Entry/exit, duplicate, aborted, track loss, RTSP outage, ID churn, door degraded, reconcile empty.

## Known limitations

- Zone phải phủ hết cửa camera nhìn thấy; nếu camera không thấy một phần cửa thì count vẫn có thể drift và chuyển Uncertain.
- Nhiều người chồng lấn thành một track sẽ bị đếm thiếu — cần reconcile ngoài.

## Bổ sung W6 (07/12/2026): sửa drift và chuẩn bị cho SOS-1

Nguồn: spec SC Analyst `02_spec_sua_bo_dem_nguoi_va_SOS1_pet_alone.md`. Mọi ngưỡng là **đề xuất chưa được anh Sỹ chốt**, đặt trong `config/sos1_pet_alone.json` (`--sos1-config`), không hard-code. Chưa có bằng chứng trên board về dòng log `occupancy=1492` gốc.

### OCC-R7: Trần hợp lý
1. `max_count` (mặc định = `--traffic-cabin-capacity`, 15). Count không vượt `max_count`.
2. ENTRY khi `count == max_count` không tăng count; đặt `Uncertain` + `drift_suspect`, tăng `occ_over_cap`.
3. Load state có `count > max_count`: dùng `0/Uncertain`, `drift_suspect`, log `occupancy state implausible count=<n> max=<m>; reset`.
4. Load state `count > 0` luôn là `Uncertain` (lineage track mất sau restart). **Đổi hợp đồng cũ:** test `count and confidence round trip` nay mong `Uncertain`.

### OCC-R8: Tự về 0 khi cabin trống theo hình ảnh
1. Khi visual empty liên tục ≥ `empty_reconcile_s` (20 s) và count chưa đáng tin (`count > 0`, `Uncertain` hoặc `drift_suspect`): `reconcile_empty()`, log `reconcile reason=visual_empty before=<n>`, tăng `occ_reconcile`. *(Mở rộng so với spec Analyst, vốn chỉ nói `count > 0`: `0/Uncertain` sau restart/outage cũng được hồi phục, nếu không SOS-1 không bao giờ chạy lại.)*
2. Visual empty hợp lệ khi: mọi khoảng giữa hai lần YOLO ≤ `empty_max_gap_ms` (1500 ms), không outage, cửa không `DoorOpen`, không person track `Tracked|Lost`, không detection người ≥ `person_thr`. Cửa mở chặn; cửa đóng **không** là bằng chứng.
3. Cửa sổ tính từ lần thấy người/cửa mở gần nhất, hoặc từ run đầu tiên sau khoảng hở/outage.
4. Sau reconcile: `Certain`, `drift_suspect=false`, `last_visual_empty_ms` cập nhật.

### OCC-R9: YOLO khi `Idle`
`Idle` chạy YOLO mỗi `idle_person_interval_ms` (1000 ms); SCRFD/recog không chạy. `0` = tắt (giữ hành vi cũ). Chỉ bật khi có occupancy counter.

### OCC-R10: Chẩn đoán không PII
Dòng health thêm `occ_in occ_out occ_unassigned_exit occ_over_cap occ_reconcile` (cộng dồn từ lúc khởi động). Mỗi lần `Certain → Uncertain` log `uncertain reason="..."`; mỗi 60 s log `uncertain_reasons <lý_do>=<số lần>,...` nếu có thay đổi.

### OCC-R11: `PresenceView`
`OccupancyGuard::view()`: `count, certain, drift_suspect, persons_visible, last_person_seen_ms, last_visual_empty_ms, last_yolo_ms`. Chỉ đọc, cập nhật tại ranh giới frame.

## Cập nhật 07/12/2026 theo quyết định anh Sỹ và review QA

- **Sức chứa tối đa 14 người (~1000 kg)** (quyết định anh Sỹ 07/12 10:32): `max_count` mặc định 14 (`config/sos1_pet_alone.json`, `OccupancyGuardConfig`), `--traffic-cabin-capacity` mặc định 14, `TripAssemblerConfig::cabin_capacity` 14. Thay mọi chỗ ghi "15" ở OCC-R7 phía trên.
- **Khởi động lại luôn `Uncertain`** (QA P1): kể cả state lưu `0/Certain`. Chỉ cửa sổ visual-empty hợp lệ mới trả về `0/Certain`.
- **Visual-empty hợp lệ cần biết chắc cửa đóng** (QA P0): `guard_door_state()` ánh xạ scheduler sang `GuardDoorState`. Adaptive tắt hoặc scheduler `Degraded` = `Unknown` và **không** reconcile (`require_known_door`, mặc định bật; tắt trong JSON nếu triển khai không có tín hiệu cửa). Trước đây `door_open=false` khi adaptive tắt nên cửa mở vẫn bị reset.
- **Reconcile tiêu thụ cửa sổ** (QA P0): sau mỗi lần reconcile cửa sổ bắt đầu lại, nên khi pipeline liên tục đánh dấu `Uncertain` (prediction-only, Degraded) vẫn không reconcile ở mỗi lần YOLO.
- **Hàng đợi SosEvent có người nhận** (QA P1): `SosEventQueue::drain()` và `stats()`; `main.cpp` drain mỗi vòng và log `event queue pushed/delivered/dropped/pending` mỗi 60 s khi có thay đổi. Gửi sang IoT Core vẫn ngoài phạm vi.
