# Design: SOS-2 phát hiện té ngã (sos2-fall-detection)

| File | Vai trò |
|---|---|
| `src/fall_config.*`, `config/fall_detection.json`, `config/fall_detection_replay.json` | Ngưỡng + loader JSON + kiểm tra miền giá trị. Test `test_fall_config` giữ JSON và mặc định không lệch nhau |
| `src/fall_detector.*` | Máy trạng thái thuần `None → Pending → Confirmed` theo từng track |
| `src/sos_event.h` | `SosEvent` + `SosEventQueue` bounded drop-oldest (giống hệt bản của nhánh SOS-1 để hai nhánh gộp được) |
| `src/door_inference.*` | `set_detect_boost_interval_ms()` |
| `src/main.cpp` | Tạo detector, gọi `update()` sau `track_views`, báo `on_track_exit()` từ sự kiện EXIT của occupancy, đặt boost trước `plan()` |

## Luồng
1. `FallDetector::update(track_views, w, h, ts, door_open)` (chỉ khi `run_person`).
2. Mỗi track Tracked/Lost thêm một mẫu. Track mới thử kế thừa lịch sử của track vừa biến mất gần đó.
3. Track vắng: ứng viên tính một mẫu không thấy; quá `still_s + lost_hold_extra_s` thì huỷ (`lost`).
4. Track hiện diện: không có ứng viên → tính baseline đứng, kiểm tra điều kiện ngã; có ứng viên → cập nhật bất động.
5. Sự kiện Start/End trả về cho `main`, đẩy vào `SosEventQueue`.

## Quyết định thiết kế
- Mọi đặc trưng chia cho `h_ref` của chính track, vì camera chéo từ trần.
- Mẫu `predicted_only` không đưa vào đặc trưng, chỉ tăng bộ đếm "không thấy" của ứng viên.
- Đồng hồ bất động **khởi động lại** khi box còn chuyển động (> 0,15 h_ref so với trung vị) hoặc chưa đủ thấp (> 0,75 h_ref). Nhờ vậy ứng viên tạo giữa lúc đang ngã vẫn đo 10 s từ lúc người nằm yên.
- Điều kiện "rơi nhanh" là ≥ 2 cặp mẫu thật liên tiếp có tốc độ mép trên ≥ `top_speed`. Hệ quả: nếu mẫu thật thưa (nhiều `predicted_only` xen kẽ) và cú ngã ngắn, có thể không đủ cặp. Test UT-F6 chỉ xen kẽ 1/4. Cần dữ liệu thật để chỉnh.
- Baseline `[t − 4 s, t − 1 s]` chồng lên cửa sổ rơi 1,5 s nên phần đầu cú ngã (ar ≤ 0,8) cũng làm baseline. Track chỉ đứng dưới ~1,5 s trước khi ngã thì không đủ 5 mẫu.
- `burst`: chỉ bật khi có thay đổi trong cửa sổ, không bật theo tư thế ổn định.

## Rủi ro đã biết
- Ngã về phía camera (box ít đổi ở góc chéo), ngồi bệt dài, trẻ em, phản chiếu inox: chưa có dữ liệu. Nếu AC-F1 < 85% hoặc AC-F3/F4 vượt ngưỡng thì chuyển sang pose model (Q1).
- Mất detection khi nằm > 1,2 s làm track bị xoá: đã giữ ứng viên, nhưng người nằm không được YOLO thấy thì chỉ log `suspected_not_visible`.
