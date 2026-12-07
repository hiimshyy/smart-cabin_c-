# Requirements: SOS-1 thú cưng một mình trong cabin (sos1-pet-alone)

Nguồn: spec SC Analyst `02_spec_sua_bo_dem_nguoi_va_SOS1_pet_alone.md` (07/12/2026), brief SC Research, test plan SC QA. Phạm vi W6: phát hiện chó/mèo + rule "một mình" chạy được và test đạt. **Không** gồm định dạng và gửi cảnh báo sang IoT Core. Phụ thuộc: bộ đếm người đã sửa (`.kiro/specs/cabin-occupancy`, OCC-R7..R11).

Mọi ngưỡng bên dưới là **đề xuất chưa được anh Sỹ chốt**; nằm trong `config/sos1_pet_alone.json` (`--sos1-config`), không hard-code.

## PET-R1: Trạng thái có thú trong cabin
1. Dùng `decode_animals()` có sẵn (COCO cat 15, dog 16, `--animal-thr` 0,8), cùng output YOLO với person, không chạy thêm NPU.
2. Chỉ tính box có điểm chân ở phía trong cabin (`side = +1`) hoặc trong counting zone (`OccupancyCounter::box_foot_in_cabin`). Box ngoài hành lang không tính.
3. `animal_present` bật khi ≥ `animal_window_min_hits` (3) trong `animal_window_runs` (5) lần chạy YOLO gần nhất; tắt khi không còn animal in cabin ≥ `animal_clear_s` (5 s).
4. Loài: `dog`, `cat`, hoặc `cat_dog`.

## PET-R2: Điều kiện "một mình"
`pet_alone` đúng khi đồng thời, liên tục ≥ `alone_hold_s` (10 s): `animal_present`; không person track (Tracked|Lost) và không detection người ≥ `person_thr`; `count == 0`; mọi khoảng YOLO ≤ `empty_max_gap_ms`; không RTSP outage. Trạng thái cửa không chặn rule.

`require_certain_count` (mặc định bật, theo test plan QA S1-06): `count` phải `Certain` và không `drift_suspect` để **bắt đầu** episode. Để **kết thúc** chỉ cần có bằng chứng người (thấy người, detection, `count > 0`), vì `Uncertain` sau outage không được làm đóng episode đang chạy.

## PET-R3: Sự kiện
1. `false → true`: `LOG_WARN("sos1", "pet_alone start cabin=%d species=%s score=%.2f")` và `SosEvent{PetAlone, Start}` vào `SosEventQueue` (bounded, drop-oldest, mặc định 32). Không gửi đi đâu.
2. Điều kiện sai liên tục ≥ `end_clear_s` (5 s): log `pet_alone end ... duration_ms=` và `SosEvent{PetAlone, End}`. Đo "sai" theo lần thấy thú thô của từng run, nên End đến đúng 5 s sau khi thú biến mất; thú chập chờn làm bộ đếm 5 s bắt đầu lại.
3. Mỗi episode đúng một Start và một End. Sau End, cooldown `cooldown_s` (30 s) trước khi Start tiếp.
4. RTSP outage hoặc khoảng YOLO > `empty_max_gap_ms`: hoãn Start, không tiến và không đóng episode đang mở.
5. Ảnh: khi Start và không có người trong khung, `AnimalSnapshotWriter` nhận một job chỉ chứa vùng cắt quanh thú (worker riêng, bounded); xem mục quyết định anh Sỹ bên dưới. Thời hạn lưu theo spec Face (04).
6. Định dạng và gửi IoT Core: ngoài phạm vi.

## PET-R4: Cấu hình
`--sos1-config PATH`, `--pet-alone-hold-s F`, `--pet-alone-enable 0|1` (CLI thắng JSON). `env.sh`: `FACE_SOS1_CONFIG`, `FACE_PET_ALONE_HOLD_S`, `FACE_PET_ALONE_ENABLE`. Áp dụng sau restart.

## Chưa có bằng chứng
Mọi tiêu chí AC-PET-* trên board và AC-OCC-5 (fps/nhiệt khi YOLO 1 Hz lúc Idle) **chưa có bằng chứng trên board** (không vào được 100.89.0.72).

## Cập nhật 07/12/2026 theo quyết định anh Sỹ và review QA

- **Có báo thú cưng ở một mình** (quyết định anh Sỹ): giữ rule `pet_alone`. Khi Start có lưu ảnh qua `AnimalSnapshotWriter`. **Quyết định anh Sỹ: không lưu ảnh người.** Hai lớp bảo vệ (QA tái kiểm 07/12 chỉ ra ảnh full-frame vẫn có thể chứa người bị detector bỏ sót):
  1. **Chỉ chụp khi không có người trong khung** (`animal_snapshot_allowed`): không có detection người nào trong lần chạy YOLO đó (với ByteTrack là từ `person_low_thr` 0,1) và không có track người nào còn sống hoặc vừa mất. Áp dụng cho cả đường cảnh báo tức thời khi thấy chó/mèo (`main.cpp`, `animal: detected`) lẫn Start của `pet_alone`. Có người đi cùng thú thì **không lưu ảnh** (chỉ log `snapshot not taken: people in frame`).
  2. **Không bao giờ lưu cả khung hình, không bao giờ lưu vùng giữa hai con thú:** mỗi box thú một file riêng (QA vòng 3 chỉ ra bounding box chung của nhiều box hoặc box vượt biên có thể thành cả khung). Mỗi box được nới `pet_alone.snapshot_crop_margin` (0,15 mỗi phía, 0 = đúng box), kẹp trong khung, cắt trước khi vào hàng đợi. **Box hoặc vùng cắt chiếm hơn `snapshot_max_area_frac` (0,25; cấu hình chỉ nhận ≤ 0,5) diện tích khung thì không lưu**; tối đa `snapshot_max_crops` file mỗi sự kiện, điểm cao trước; **4 là trần cứng** (`kSnapshotMaxCropsCeiling`): cấu hình lớn hơn 4 bị từ chối khi nạp và writer cũng tự kẹp ở 4 (QA vòng 4). Tên file luôn duy nhất: `cabin<id>_<loài>_<thời gian>_e<số sự kiện>_c<số crop>.jpg`; nếu tên đã tồn tại (writer thứ hai, khởi động lại cùng mili giây) thì thêm `_dupN`. **Không bao giờ ghi đè, và việc giữ tên là nguyên tử** (QA vòng 5: `access()` rồi `imwrite()` có khoảng hở): ảnh được mã hoá vào bộ nhớ trước (`cv::imencode`), rồi tên được giữ bằng `open(O_CREAT|O_EXCL)` và ghi vào đúng fd đó; ghi lỗi thì xoá file dở. `saved_count` chỉ tăng khi cả file đã ghi xong. Không có box nào trong giới hạn thì không lưu gì (đếm vào `rejected_count`). Đường pet-alone chỉ đưa các con thú nằm trong cabin vào writer.
  Giới hạn: người bị bỏ sót hoàn toàn và đứng sát thú vẫn có thể lọt vào vùng cắt; chưa có clip thật để đo. Ảnh dùng cùng thời hạn lưu animal snapshot (30 ngày) của spec Face.
- **Start cần thấy thú ở lần chạy hiện tại** (QA P1): `animal_present` có độ trễ 5 s nên có thể còn bật khi thú đã đi; trước đây Start có thể phát khi đã hết thú (ảnh cabin trống). Nay Start chờ lần chạy tiếp có thú; đồng hồ giữ 10 s vẫn chạy.
- **Loài không bao giờ đoán** (QA P1): mask rỗng không còn đọc thành `dog`; dùng loài của lần thấy cuối, hoặc `unknown`.
- **`max_count` 14**, restart luôn `Uncertain`, cửa phải biết chắc là đóng: xem `.kiro/specs/cabin-occupancy/requirements.md`, mục cập nhật 07/12.
