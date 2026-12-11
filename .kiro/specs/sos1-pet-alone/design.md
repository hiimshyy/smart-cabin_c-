# Design: SOS-1 thú cưng một mình (sos1-pet-alone)

## Thành phần

| File | Vai trò |
|---|---|
| `src/sos_event.h` | `SosEvent` (PetAlone/Fall, Start/End) và `SosEventQueue` bounded drop-oldest, dùng chung với SOS-2 |
| `src/sos1_config.*` | Ngưỡng OCC-R7..R9 và PET-R1..R3; nạp từ `config/sos1_pet_alone.json`, kiểm tra miền giá trị |
| `src/occupancy_guard.*` | Visual-empty reconcile và `PresenceView` |
| `src/pet_alone_rule.*` | Máy trạng thái PET-R1..R3, thuần, nhận `PetObservation` mỗi lần YOLO |
| `src/main.cpp` | Nối: tính `PersonObservation`/`PetObservation`, đẩy `SosEvent` vào queue, enqueue ảnh khi Start |

## Luồng mỗi lần YOLO (`run_person`)
1. `counter.update(track_views, ...)`.
2. Đếm `confirmed_tracks` (Tracked|Lost) và `person_dets` (score ≥ `--person-thr`).
3. `guard.on_yolo_run(counter, obs)`: có thể `reconcile_visual_empty`.
4. Với mỗi `AnimalDet`: giữ nếu `counter.box_foot_in_cabin()`; đếm dog/cat.
5. `pet_alone_rule->update(PetObservation)`: trả 0 hoặc 1 `SosEvent`; main push vào `SosEventQueue`; ảnh khi Start.
6. Khi không có frame: `guard.on_no_frame()` và `pet_alone_rule->update({frame_valid=false})`.

## Quyết định thiết kế
- Thời gian dùng `tracker_frame.timestamp_ms` (steady clock), không đếm frame (YOLO 1–15 Hz).
- Không I/O, không khoá, không cấp phát lớn trên luồng frame; ảnh đi qua `AnimalSnapshotWriter` (worker riêng).
- `End` đánh giá bằng lần thấy thú thô, `Start` bằng `animal_present` đã lọc chập chờn. Nhờ đó End đến sau đúng `end_clear_s` kể từ lần thấy thú cuối.
- Điều kiện Start yêu cầu count `Certain`, End thì không (xem requirements), tránh episode chớp tắt quanh outage.
- `duration_ms` của End = từ Start đến lúc điều kiện bắt đầu sai (không tính 5 s chờ đóng).

## Rủi ro đã biết
- Thú che khuất bởi người ở góc chết: có thể Start sai. Cần AC-PET-2 trên board.
- Đồ chơi nhồi bông có thể bị YOLO nhận là chó/mèo; không dùng để kết luận đạt.
- Chưa đo fps/nhiệt khi YOLO 1 Hz lúc `Idle`.
