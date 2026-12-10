# Đề xuất Kiến trúc & Lựa chọn Phần cứng: Smart Cabin + PdM + Voice Floor Calling (Cụm 3–4 Thang máy)

**Đơn vị:** Công ty DAT Group
**Phạm vi:** Thiết kế hệ thống phần cứng cho triển khai đồng thời **Smart Cabin (Vision AI)** + **Bảo trì dự đoán (PdM)** + **Gọi tầng bằng giọng nói (Voice Floor Calling)** cho tối thiểu **3–4 thang máy** trên 1 cụm.
**Ngày lập:** 10/12/2026
**Trạng thái:** Đề xuất kỹ thuật (chờ chốt qua PoC 2 tuần và báo giá nhà cung cấp trước khi mua lô thương mại)

> **Lưu ý về nguồn số liệu:** Các số liệu đo hiệu năng hiện tại của Smart Cabin (Orange Pi 4 Pro / Allwinner A733) trích từ nhật ký vận hành thực tế trong [`docs/sales/03_technical_datasheet.md`](sales/03_technical_datasheet.md) và [`README.md`](../README.md). Các thông số kỹ thuật và mức giá phần cứng mới (USD) là giá tham khảo thị trường quốc tế (chưa bao gồm VAT, vận chuyển và chiết khấu số lượng OEM) — cần lấy báo giá chính thức từ nhà phân phối trước khi chốt BOM thương mại.

---

## 1. Yêu cầu thiết kế đã thống nhất

| Trục thiết kế | Yêu cầu chốt |
|---|---|
| **Kiến trúc triển khai** | **Hybrid:** 1 Edge AI Box trung tâm (All-in-one) đặt tại phòng máy / tủ kỹ thuật + các node mỏng (mic/loa/cảm biến PdM) gắn tại từng cabin và máy kéo |
| **Công suất mục tiêu** | **3–4 thang máy / box** chạy đồng thời giờ cao điểm (cả 4 thang cùng mở cửa có người) + **~30% headroom** cho nâng cấp mô hình |
| **Smart Cabin (Vision AI)** | 3–4 luồng camera IP 1080p @ 25 FPS: giữ pipeline hiện tại (`YOLOv5s/v8s` + `SCRFD 2.5G` + `FaceRecog` + `ByteTrack`) + dự phòng mở rộng **Liveness** (chống ảnh/video giả), **FaceRecog nặng hơn** (VD: ArcFace/ResNet) và sự cố cơ bản (ngã, kẹt cửa, vật nuôi) |
| **Voice Floor Calling** | **100% Offline trên Edge AI Box:** node cabin đảm nhiệm thu âm mic array có **AEC/NS/Beamforming** + phát loa phản hồi (TTS) qua mạng LAN; Edge Box chạy **VAD/Wake-word + ASR tiếng Việt/Anh + TTS** cho 3–4 cabin |
| **PdM (Bảo trì dự đoán)** | Cảm biến rung/gia tốc độ phân giải trung–cao (**1–10 kHz** gắn máy kéo, phanh, cửa hoặc cabin) + nhiệt độ/dòng điện + thanh ghi bộ điều khiển INVT; node cảm biến tiền xử lý/đóng gói → Edge Box chạy phân tích phổ (**FFT**) & mô hình ML/DL phát hiện bất thường |
| **Dịch vụ chạy chung** | **All-in-one** trên cùng Edge AI Box: `IoT Core`, `Embody Edge Web`, `Nginx`, CSDL (`PostgreSQL`/TimescaleDB, `SQLite WAL`, và `MongoDB` nếu cấu hình đủ RAM) |
| **Môi trường lắp đặt** | Chuẩn khắc nghiệt nhất (đáp ứng cả **phòng máy nóng/bụi/nhiễu EMI biến tần** lẫn **tủ điện nhỏ của thang không phòng máy MRL**): **fanless công nghiệp, gọn, dải nhiệt rộng (môi trường 50–55°C), nguồn 24 VDC**, có watchdog phần cứng |
| **Kết nối cabin ↔ box** | Chuẩn hóa **Ethernet/IP (PoE)** cho toàn bộ thiết bị trong cabin (Camera + Node Voice/PdM). Cáp dẹt có sẵn LAN thì cắm trực tiếp; thang cải tạo không có dây LAN dùng **cầu nối không dây giếng thang (Elevator Wi-Fi Bridge)** hoặc **bộ truyền LAN+PoE qua 2 dây (2-wire PoE)** |
| **Ngân sách & Chuỗi cung ứng** | Trần BOM cho **1 Edge AI Box trung tâm < 600 USD** (chấp nhận tách Switch PoE công nghiệp & bộ chuyển đổi RS485 ra ngoài). Chấp nhận hãng công nghiệp tầm trung / OEM-ODM (có CE/FCC, nguồn cung 3–5 năm) và/hoặc tự tích hợp từ SoM/SBC + carrier công nghiệp + vỏ nhôm fanless thương hiệu DAT Group |
| **Lộ trình node biên** | **2 giai đoạn:** Giai đoạn 1 dùng phần cứng có sẵn (**COTS**) để triển khai nhanh; Giai đoạn 2 thiết kế **PCB OEM riêng của DAT Group** để giảm BOM |

---

## 2. Đường cơ sở hiệu năng hiện tại (Baseline — 1 cabin trên Orange Pi 4 Pro)

Số liệu vận hành thực tế 15 ngày của phần mềm hiện tại (`face_recog_app`) trên **Orange Pi 4 Pro (Allwinner A733, 3 TOPS INT8, 1 lõi NPU VIPLite, 4 GB RAM)** phục vụ **1 cabin**:

- **Đầu vào:** 1 luồng RTSP `1920×1080 @ 25 FPS`.
- **Thời gian xử lý từng chặng (trung vị / P95):**
  - Tiền xử lý letterbox `640×640` (CPU): `6,2 ms` / `9,9 ms`
  - `YOLOv5s` 640×640 uint8 (NPU): `36,2 ms` / `64,7 ms` (giới hạn 15 Hz khi cửa mở nhờ `door_inference`)
  - `SCRFD 2.5G` 640×640 uint8 (NPU): `10,7 ms` / `13,8 ms`
  - `MobileFaceNet` 112×112 uint8 (NPU): P95 `3,7 ms` / cửa sổ nhận diện
- **Tài nguyên tiến trình (1 cabin):** CPU trung vị `10,1%` (P95 `15,7%`), RAM trung vị `183 MB` (P95 `402 MB`).
- **Độ chính xác nhận diện hiện tại (tập mẫu People UI, ngưỡng Cabin 2 `0,42`):** Nhầm giữa cư dân `0%`, Stranger-FAR `0,25%`, TAR đơn mẫu `68,4%` (còn dư địa cải thiện lớn khi nâng từ uint8 sang FP16 hoặc backbone mạnh hơn).

**Suy ra nhu cầu phần cứng khi gom 4 cabin + thêm Liveness + Voice Offline + PdM + All-in-one DB:**
- **Giải mã video:** tối thiểu 4 luồng 1080p@25fps bằng **phần cứng (VPU/NVDEC)**.
- **Năng lực AI (Vision):** tối thiểu **≥ 20–30 TOPS thực tế** (gấp 7–10× A733 để gánh đồng thời 4 luồng + Liveness + FaceRecog chính xác hơn + 30% headroom).
- **Voice ASR + PdM + All-in-one DB:** cần CPU đa nhân mạnh (tối thiểu lớp Cortex-A76/A78) và **RAM ≥ 16 GB** (hoặc **8 GB** nếu bắt buộc tối ưu/cắt giảm mạnh tầng DB & gom 1 tiến trình AI duy nhất).

---

## 3. Kiến trúc phần cứng tổng thể (cụm 3–4 thang máy)

```text
[TRONG TỪNG CABIN × 3–4]                       [GIẾNG THANG]              [PHÒNG MÁY / TỦ ĐIỆN MRL]
┌──────────────────────────────┐                                       ┌─────────────────────────────────────┐
│ • IP Camera 1080p PoE (RTSP) │                                       │ Industrial PoE Switch (8-port,      │
│ • Node Voice + IMU PoE:      │   Cat5e/6 trong cáp dẹt               │ 48VDC DIN-rail, VLAN cô lập)        │
│   - Mic Array AEC (XVF3800)  ├───(hoặc Wi-Fi Bridge / 2-wire PoE)───►│       │                             │
│   - Amp + Loa 3–5W (TTS)     │                                       │       ▼ GbE LAN                     │
│   - IMU 3 trục (IIS3DWB)     │                                       │ ┌─────────────────────────────────┐ │
└──────────────────────────────┘                                       │ │ EDGE AI BOX TRUNG TÂM (24 VDC)  │ │
                                                                       │ │ (Fanless Aluminum, 256GB SSD)   │ │
[MÁY KÉO / PHANH / TỦ INVT × 3–4]                                      │ │ • Vision AI (4× 1080p + Liven.) │ │
┌──────────────────────────────┐                                       │ │ • Voice Offline (VAD+ASR+TTS)   │ │
│ • Cảm biến rung MEMS 1–10kHz │─── RS485 cách ly (Modbus RTU) ───────►│ │ • PdM (FFT + Anomaly ML/DL)     │ │
│ • Nhiệt độ / Dòng động cơ    │    hoặc Ethernet/MQTT                 │ │ • IoT Core + Embody Edge + DB   │ │
│ • Bộ điều khiển thang INVT   │─── RS485 cách ly / Gateway IoT Core ─►│ └─────────────────────────────────┘ │
└──────────────────────────────┘                                       │ Nguồn DIN-rail: 24VDC + 48VDC PoE   │
                                                                       └─────────────────────────────────────┘
```

---

## 4. So sánh & Lựa chọn Edge AI Box trung tâm (Trần < 600 USD)

### 4.1. Bảng so sánh tổng quan 8 nền tảng ứng viên

| Nền tảng / Đại diện tiêu biểu | SoC & Năng lực AI | RAM & Giải mã 1080p | Sẵn bản công nghiệp fanless 24VDC? | Độ chín SDK (Vision + Voice + PdM) | Giá ước tính trọn box (USD) | Kết luận sơ loại |
|---|---|---|---|---|---|---|
| **1. NVIDIA Jetson Orin Nano 8GB Super** *(OEM carrier + vỏ fanless)* | Ampere GPU<br>**67 TOPS** (Super 25W) | **8 GB dùng chung**<br>NVDEC ~7 luồng *(không NVENC)* | **Tốt** (Seeed J3011 / carrier OEM + vỏ nhôm fanless) | **Xuất sắc** — 1 SDK duy nhất (`CUDA/TensorRT/DeepStream`) | **460 – 580** *(OEM)*<br>*(Seeed J3011 lẻ: 744–800)* | **Vào chung kết (Hướng 1)** — R&D nhanh nhất, mua dễ nhất tại VN, nhưng cần tối ưu 8 GB RAM |
| **2. Raspberry Pi CM5 (16GB) + Hailo-8** *(Seeed reComputer Industrial R2135 / R2145; PoC bằng Pi 5 + AI HAT+)* | 4× Cortex-A76 + **Hailo-8**<br>**26 TOPS INT8** | **16 GB RAM** + 64 GB eMMC + NVMe<br>**Chỉ H.265 cứng** *(không H.264/Encode)* | **Rất tốt** — box CN sẵn vỏ IP40 `-20~65°C`, 9–36 VDC, RS485 cách ly, vòng đời đến **2036** | **Rất tốt** — `apt install hailo-all` chính chủ, cực dễ triển khai | **430 – 585** *(sẵn box CN hoàn chỉnh!)* | **Vào chung kết (Hướng 2)** — Cân bằng xuất sắc giữa **16 GB RAM, giá < 600 USD sẵn vỏ CN & mua dễ tại VN** *(yêu cầu camera xuất H.265)* |
| **3. RK3588J (16GB) + M.2 Hailo-8** *(ODM Box / Rock 5T + Hailo-8 26T)* | 6 TOPS (RKNN) + **26 TOPS** (Hailo-8) = **32 TOPS** | **16 GB host**<br>Decode 16+ luồng H.264/H.265 + **có Encode & RGA** | **Rất tốt** — chip công nghiệp `RK3588J` (`-40~85°C`); bản Hailo Key A+E không tranh khe NVMe | **Tốt** — `HailoRT` cho Vision; Voice/PdM/FP16 FaceRecog trên RK3588J | **455 – 560** | **Vào chung kết (Hướng 3B)** — Mạnh nhất về Video (H.264 + Encode + RGA) & CPU 8 nhân |
| **4. RK3588J (16GB) + M.2 Axera AX8850** *(Radxa Rock 5T / ODM Box + Radxa AX-M1)* | 6 TOPS (RKNN) + **24 TOPS** (AX8850) = **30 TOPS** | **16 GB host + 8 GB trên card**<br>Decode 16+ luồng + **có Encode** | **Rất tốt** — cần 2 khe Key M hoặc SATA + Key M | **Khá** — `AXCL/Pulsar2` chạy cả Vision + Whisper/SenseVoice; chưa bán tại VN | **400 – 520** | **Dự phòng OEM lớn (Hướng 3A)** — Hiệu năng/giá tốt nhất nhưng thiếu kênh bán tại VN |
| **5. Orange Pi 6 / Radxa Orion O6** *(CIX P1 / CD8180)* | 12-core Armv9<br>**~30 TOPS NPU** | **16–32 GB LPDDR5**<br>Decode 8K | **Chưa sẵn** — chủ yếu SBC/Mini-ITX thương mại, thiếu vỏ MRL 24VDC | **Còn non** — CIX NOE SDK rất mới, rủi ro kẹt operator giống A733 VIPLite | 250 – 400 *(chưa vỏ CN)* | **Tạm hoãn** — Chỉ nên mua 1 board theo dõi R&D |
| **6. Orange Pi AIpro (20T)** *(Huawei Ascend 310B)* | 4-core TaiShan<br>**20 TOPS INT8** | **12–24 GB**<br>DVPP decode rất khỏe | **Chưa sẵn** — board gốc có quạt, nguồn 20V Type-C | **Trung bình–Khá** — CANN SDK đóng, chủ yếu tiếng Trung; CPU 4 nhân yếu cho All-in-one | 250 – 350 *(chưa vỏ CN)* | **Không ưu tiên** — CPU yếu & rủi ro nhạy cảm thương hiệu Huawei ở dự án FDI |
| **7. Radxa Fogwise AirBox** *(Sophgo SG2300X / BM1684X)* | 8× Cortex-A53<br>**24 TOPS** | **16 GB**<br>Decode 16–32 luồng | **Khá** — sẵn vỏ nhôm CNC (nguồn 12V) | **Trung bình** — TPU-MLIR chạy tốt AI nhưng **CPU 8×A53 quá yếu** cho DB + Node + PdM | 250 – 320 | **Loại** — Nghẽn CPU khi chạy All-in-one |
| **8. D-Robotics RDK S100 / Radxa AIRbox Q900** | 80 TOPS (BPU) / 200 TOPS (IQ-9075) | 12 GB / 36 GB | **Chưa** — thiên về devkit / box có quạt | SDK đặc thù (OpenExplorer / Qualcomm QNN) | 599 – 850 | **Loại cho lô đầu** — Vượt ngân sách khi đóng gói công nghiệp fanless 24VDC |

---

### 4.2. Phân tích chuyên sâu Hướng 1: **NVIDIA Jetson Orin Nano 8GB Super (OEM Fanless)**

**Cấu hình phần cứng đề xuất:**
- **Phương án OEM đạt trần < 600 USD:** `Jetson Orin Nano 8GB Production Module (SoM)` (~249–299 USD) + `Industrial Carrier Board` (9–36 VDC, M.2 NVMe, RS485, WDT; VD: Seeed J301/J401 hoặc carrier ODM ~110–160 USD) + `SSD M.2 NVMe công nghiệp 256 GB` (~40–50 USD) + `Vỏ nhôm CNC/đùn fanless DAT Group` áp nhiệt trực tiếp lên SoM (~60–80 USD) → **Tổng ~460–580 USD**.
- **Phương án Pilot nhanh (COTS sẵn vỏ):** **Seeed Studio reComputer Industrial J3011** (Orin Nano 8GB, fanless `-20~60°C`, 12–24 VDC, 2× GbE có 1× PoE PSE, RS485/232, CAN, 4×DI/4×DO, DIN-rail) — giá lẻ ~744–800 USD (vượt trần 600 USD khi mua lẻ, nhưng có sẵn CE/FCC và cơ khí nhiệt kiểm chứng để đưa ra công trình thí điểm ngay).
- **Lợi thế nâng cấp 260-pin:** Chuẩn chân SO-DIMM 260-pin tương thích trực tiếp với **Jetson Orin NX 16GB (100–157 TOPS)** → nếu sau này mở rộng 6–8 thang hoặc thêm model nặng, chỉ cần thay SoM trên cùng carrier và vỏ nhôm.

**Các ràng buộc kỹ thuật bắt buộc tuân thủ trên Orin Nano 8GB:**
1. **Ngân sách RAM 8 GB dùng chung (CPU + GPU) — Bắt buộc tinh gọn phần mềm:**
   - **Gom 4 luồng Vision vào 1 tiến trình duy nhất** (DeepStream hoặc C++ multi-stream TensorRT dùng chung 1 bộ engine dynamic batch `1..4`) thay vì 4 tiến trình riêng như trên A733 (tránh tốn ~1,5 GB chi phí CUDA context lặp lại).
   - **Bỏ MongoDB**, gộp dữ liệu sang **PostgreSQL (+ TimescaleDB)** (giới hạn `shared_buffers` ~256–384 MB) + **SQLite WAL** (`residents.db`, `traffic.db`).
   - **Voice ASR dùng Sherpa-ONNX (Zipformer tiếng Việt streaming + Silero VAD)** + TTS nhẹ (Piper/âm thanh tĩnh), tránh nạp Whisper Medium/Large FP16.
   - Dự toán RAM mục tiêu: OS headless (~0,8 GB) + Vision 4 luồng (~2,0–2,5 GB) + Voice (~0,4–0,6 GB) + PdM (~0,3–0,4 GB) + IoT Core/Embody/DB (~0,9–1,2 GB) = **~4,4–5,5 GB / 8 GB** (bật thêm `zram` 4 GB dự phòng).
2. **Không có NVENC (Hardware Video Encoder):**
   - Giải mã 4 luồng 1080p bằng `nvv4l2decoder` (NVDEC) rất mượt, nhưng nếu bật `EventVideoRecorder` thì **không được giải mã rồi mã hóa lại bằng CPU**; phải chuyển sang **remux trực tiếp gói H.264 gốc từ luồng RTSP** (ring-buffer packet copy, tốn ~0% CPU/GPU).

---

### 4.3. Phân tích chuyên sâu Hướng 2: **Raspberry Pi CM5 (16 GB) + Hailo-8 (26 TOPS)** *(PoC bằng Pi 5 + AI HAT+)*

**Điểm nổi bật:** Đây là phương án duy nhất đạt **box công nghiệp fanless 24 VDC hoàn chỉnh sẵn vỏ + 16 GB RAM + Hailo-8 26 TOPS ngay dưới trần 600 USD** mà không cần tự thiết kế carrier board.

- **Bản PoC/Lab (mua nhanh tại VN):** `Raspberry Pi 5 16GB` + `Raspberry Pi AI HAT+ (26 TOPS, Hailo-8)`. Tích hợp Hailo-8 chính chủ trên Raspberry Pi OS cực nhàn (`apt install hailo-all`, không phải tự biên dịch kernel module), **tương thích nhị phân 100%** với bản công nghiệp CM5.
  - **Lý do KHÔNG lắp trực tiếp Pi 5 + AI HAT+ vào tủ MRL thương mại:** (1) Chỉ có **1 cổng PCIe x1 FFC** → cắm `AI HAT+` là mất khe NVMe SSD (không dùng microSD 24/7); (2) Nguồn 5V/5A USB-C, dải nhiệt thương mại `0~50°C`, `AI HAT+` che kín mặt trên khiến không thể làm fanless ở 55°C (quạt Active Cooler dễ kẹt bụi); (3) Cáp dẹt FFC dễ lỏng khi rung, không có RS485 cách ly.
- **Bản thương mại công nghiệp (< 600 USD):** **Seeed reComputer Industrial R2135 / R2145** *(dùng Compute Module 5 — cùng chip BCM2712 4× Cortex-A76 @ 2,4 GHz)*:
  - **RAM & Lưu trữ:** **16 GB LPDDR4X + 64 GB eMMC onboard + khe M.2 NVMe** (giải quyết triệt để nút thắt lưu trữ của Pi 5).
  - **Chuẩn tủ MRL:** Vỏ nhôm **fanless IP40 (-20°C ~ +65°C)**, nguồn **9–36 VDC (24 VDC)**, **RS485 cách ly**, Dual Ethernet, **Hardware Watchdog**, RTC, DIN-rail, cam kết nguồn cung đến **2036**.
  - **Giá tham khảo:** **430 – 585 USD** (bản AI Box `R2135/R2145` tùy cấu hình RAM/eMMC; bản nhiều I/O `R2045` giá cao hơn ~750–950 USD).

**2 Ràng buộc kỹ thuật bắt buộc lưu ý trên BCM2712 (Pi 5 / CM5):**
1. **Chỉ có giải mã phần cứng H.265 (HEVC 4K60) — KHÔNG có giải mã cứng H.264 và KHÔNG có Encode cứng:**
   - **Bắt buộc cấu hình cả 4 camera IP trong cabin xuất chuẩn H.265 (HEVC)** để giải mã bằng phần cứng (nếu để H.264 sẽ phải decode bằng CPU, ngốn mạnh 4 nhân A76).
   - `EventVideoRecorder` dùng remux copy trực tiếp từ RTSP (0% CPU/GPU), giống Jetson Orin Nano.
2. **CPU 4 nhân (`4× A76`) & không có RGA phần cứng:**
   - Vision (YOLO + SCRFD + FaceRecog + Liveness) chạy hoàn toàn trên **Hailo-8 (26 TOPS)**; bước letterbox `640×640` chạy CPU NEON (~12–20% tổng 4 nhân cho 4 luồng). Cần kiểm chứng độ tải CPU ở PoC khi chạy đồng thời 4 luồng Vision + Sherpa-ONNX Voice + PdM FFT + PostgreSQL/MongoDB.

---

### 4.4. Phân tích chuyên sâu Hướng 3: **Rockchip RK3588J (16 GB Industrial) + Card M.2 AI**

*(Lưu ý sự khác biệt giữa `RK3588` thương mại trên Orange Pi 5 Plus/Max và `RK3588J` công nghiệp: tương thích chân FCBGA-1088 và SDK 100%, nhưng `RK3588J` đạt dải nhiệt `-40~85°C` với xung an toàn `1,6 GHz Normal / 2,0 GHz Overdrive` cho độ bền 24/7 5–10 năm, đi kèm linh kiện bo mạch công nghiệp 9–36 VDC thay vì 5V USB-C.)*

**Cấu hình phần cứng đề xuất (< 600 USD):**
- **Lựa chọn 3-ODM (Box công nghiệp bán sẵn):** Box fanless `RK3588J` (`-40~85°C`, 16 GB RAM, 64 GB eMMC, 9–36 VDC, 2× GbE, 2× RS485 cách ly, DIN-rail, có sẵn **2 khe M.2** hoặc **1 khe M.2 Key M + 1 cổng SATA 3.0**) từ nhà cung cấp công nghiệp/Forlinx OEM (~250–340 USD) + Card M.2 AI + SSD công nghiệp 256 GB (~40–50 USD). *(Tham chiếu thương hiệu TQ bán lẻ: Firefly EC-A3588JQ / EC-I3588J giá lẻ ~499–679 USD, phù hợp làm mốc đối chứng.)*
- **Lựa chọn 3-OEM (Tự đóng gói thương hiệu DAT Group):** **Radxa Rock 5T (bản RK3588J 16 GB, có sẵn 2× M.2 Key M + 2× 2.5GbE)** (~270–310 USD) + **Card M.2 AI** + **NVMe 256 GB công nghiệp** (~40 USD) + **vỏ nhôm fanless CNC** (áp nhiệt cả SoC lẫn M.2) + mạch nguồn 24V→12V cách ly + Eth-RS485 cách ly (~90–120 USD) → **Tổng ~510–580 USD**.

**Lựa chọn thanh M.2 AI & Cạm bẫy khe cắm:**
- **Hailo-8 M.2 (Hướng 3B — 26 TOPS INT8, ~2,5 W điển hình / đỉnh 8,6 W, ~150–180 USD):**
  - Có bản **Key A+E (2230)** cắm được vào khe Wi-Fi (không tranh khe NVMe Key M!).
  - Tối ưu cực tốt cho Vision (`HailoRT`, Model Zoo chuẩn quốc tế, ít rào cản thương hiệu ở dự án FDI); Voice ASR & PdM chạy trên CPU/NPU của RK3588J.
- **Radxa AICore AX-M1 (Hướng 3A — Axera AX8850, 24 TOPS INT8, 8 GB RAM riêng, VPU 16 kênh, ≤ 8 W, ~100–120 USD):**
  - Chuẩn **M.2 2280 Key M** (trùng chuẩn khe NVMe!). Bắt buộc bo mạch phải có **2 khe M.2 Key M** (như Rock 5T) hoặc dùng **SATA SSD / eMMC 128 GB** cho OS+DB để nhường khe Key M cho AX-M1.
  - Hỗ trợ Transformer native → chạy được cả **Vision** lẫn **Whisper / SenseVoice / MeloTTS** trực tiếp trên card mà không ăn vào 16 GB RAM host.

**Phân bổ tải cho 4 thang đồng thời trên Hướng 3:**

| Khối tác vụ | Với **Axera AX8850 (AX-M1)** | Với **Hailo-8 (26 TOPS)** |
|---|---|---|
| Decode 4× 1080p + Letterbox 640×640 | RK3588 **MPP + RGA** *(hoặc VPU AX8850)* — <2 ms | RK3588 **MPP + RGA** — <2 ms |
| `YOLOv5s/v8s` + `SCRFD 2.5G` + `Liveness` | **AX8850 NPU** (INT8) | **Hailo-8 NPU** (INT8) |
| `FaceRecog` (MobileFaceNet / ArcFace R50) | **AX8850** *(hoặc RK3588 NPU **FP16**)* | **RK3588 NPU 6 TOPS ở chế độ FP16** *(tránh tụt TAR do uint8)* |
| `ByteTrack` + `MatchEngine` + `FloorCall` + `Traffic` | RK3588J CPU (tái sử dụng 100% C++17) | RK3588J CPU (tái sử dụng 100% C++17) |
| Voice Offline (4 cabin Việt/Anh) | **AX8850** (Whisper/SenseVoice) hoặc **CPU** (Sherpa-ONNX) | **RK3588J CPU / RKNN** (Silero VAD + Sherpa-ONNX Zipformer + Piper TTS) |
| PdM (1–10 kHz FFT + ML/DL) | RK3588J CPU (FFT) + RKNN (1D-CNN/AE) | RK3588J CPU (FFT) + RKNN (1D-CNN/AE) |
| IoT Core + Embody Edge + PG + MongoDB + SQLite | RK3588J CPU + **16 GB RAM** (giữ nguyên toàn bộ stack hiện có) | RK3588J CPU + **16 GB RAM** (giữ nguyên toàn bộ stack hiện có) |

---

## 5. Phần cứng các khối ngoại vi (Lộ trình 2 giai đoạn)

### 5.1. Hạ tầng tủ điện & truyền dẫn giếng thang
- **Industrial PoE Switch (DIN-rail, fanless, `-40~75°C`):** 8 port PoE+ 802.3at + 2 Uplink GbE (VD: *Teltonika TSW200 / Advantech EKI-2525P / Ruijie / Hikvision Industrial*). Thiết lập **VLAN cô lập** giữa mạng thiết bị AI–Camera–IoT Core và mạng tòa nhà theo đúng yêu cầu an ninh tại [`docs/sales/03_technical_datasheet.md`](sales/03_technical_datasheet.md#L268-L275).
- **Nguồn DIN-rail công nghiệp (Mean Well NDR/EDR):** 1 nguồn **24 VDC (120 W)** cho Edge Box + RS485 + cảm biến PdM phòng máy; 1 nguồn **48 VDC (120–240 W)** cho Switch PoE.
- **Cách ly RS485 (INVT & PdM):** Nếu Edge Box không có RS485 cách ly quang onboard, dùng bộ **Ethernet-to-RS485 DIN-rail cách ly** (VD: *Waveshare RS485 TO POE ETH (B)* hoặc *USR-DR302*, ~20–30 USD) để ngăn nhiễu EMI biến tần lan vào bo mạch chính.
- **Giải pháp cho thang cải tạo (cáp dẹt không có sẵn dây LAN):**
  - *Phương án 1:* **Cầu nối không dây giếng thang 5 GHz** (VD: *Ruijie RG-EST310 / Ubiquiti NanoStation Loco / Hikvision DS-3WF02C*, ~45–60 USD/cặp, băng thông thực >100 Mbps).
  - *Phương án 2:* **Bộ truyền LAN + PoE qua 2 dây (2-wire PoE Extender)** tận dụng cặp dây dự phòng trong cáp dẹt (VD: *Dahua LR1002 / Hikvision 2-wire PoE*).

### 5.2. Node Cabin (Camera IP + Voice Floor Calling + PdM cabin)
Do cabin thang máy là hộp kim loại kín cộng hưởng vang mạnh kèm tiếng quạt/động cơ và loa thông báo tầng, **bắt buộc xử lý khử vọng (AEC) + lọc ồn (NS) + Beamforming bằng DSP cứng ngay tại cabin** trước khi truyền audio về Edge Box.

- **Camera IP (1 chiếc/cabin):** Dome/pinhole IP PoE 2 MP (1080p@25fps), góc rộng 2,8 mm, WDR ≥ 120 dB chống ngược sáng từ sảnh, hỗ trợ cả **H.264 và H.265 (HEVC)** ổn định RTSP (~45–70 USD). *(Bắt buộc bật H.265 nếu dùng Hướng 2: CM5 + Hailo-8.)*
- **Node Voice + IMU Cabin:**
  - **Giai đoạn 1 (COTS lắp nhanh):**
    - Micro array có DSP cứng: **Seeed ReSpeaker XVF3800 4-Mic Array** (chip XMOS XVF3800: full-duplex AEC, beamforming, de-reverberation, lọc ồn tĩnh, AGC 60 dB; ~45–60 USD) + loa 3–5 W.
    - Host PoE mini trong cabin: board Linux siêu gọn có PoE (VD: *Orange Pi Zero 3 / Raspberry Pi Zero 2W + PoE HAT / Luckfox Pico Ultra PoE*, ~25–40 USD) thu audio sạch qua USB/I2S, phát TTS ra loa, đồng thời đọc thêm 1 cảm biến IMU 3 trục (*ST IIS3DWB* hoặc *BMI270*) qua SPI/I2C và gửi về Edge Box qua 1 dây LAN PoE duy nhất (RTP/Opus/PCM 16 kHz + MQTT).
  - **Giai đoạn 2 (PCB OEM DAT Group):** Thiết kế 1 bo mạch âm trần/âm vách chuẩn **PoE 802.3af** tích hợp: `MCU/Linux SoM gọn + XMOS XVF3800 (4 mic MEMS PDM) + Class-D Amp 5W + IMU ST IIS3DWB` → giảm BOM node cabin xuống còn **~45–65 USD/cabin**.

### 5.3. Node PdM phòng máy (máy kéo, phanh, cửa)
- **Giai đoạn 1 (COTS công nghiệp):**
  - Cảm biến rung MEMS công nghiệp 3 trục băng thông rộng (**1–10 kHz**) + nhiệt độ vỏ máy (IP67, gắn ren M6/nam châm lên gối bi máy kéo/động cơ).
  - *Lưu ý giao thức truyền:* RS485 Modbus RTU (115,2 kbps) phù hợp đọc chỉ số đã tính sẵn tại cảm biến (RMS, Peak, Crest Factor, dải phổ cơ bản) hoặc lấy mẫu **burst waveform theo khung thời gian** sau mỗi chuyến chạy. Nếu mô hình DL trên Edge Box cần **raw waveform 10 kHz liên tục**, bắt buộc chọn cảm biến/gateway đẩy qua **Ethernet (UDP/TCP/MQTT)**.
  - Kết hợp đọc trực tiếp dòng điện, tần số, trạng thái cửa và mã lỗi từ thanh ghi bộ điều khiển **INVT** qua IoT Core hiện có (bổ sung biến dòng kẹp CT + module AI/Modbus khi cần giám sát thêm phanh/động cơ cửa).
- **Giai đoạn 2 (PCB OEM DAT Group):** Node PdM dùng `STM32H7 / ESP32-S3 + Ethernet PoE (hoặc RS485 tốc độ cao) + cảm biến gia tốc công nghiệp ST IIS3DWB (6 kHz flat, 26,7 kHz ODR) hoặc Analog Devices ADXL1002 (11 kHz)` → tự nén buffer rung theo từng chuyến chạy (`cabin_run`) rồi đẩy về Edge Box phân tích FFT + Anomaly Detection.

---

## 6. Yêu cầu cơ khí, nhiệt, lưu trữ & độ tin cậy 24/7 trong tủ MRL

1. **Thiết kế tản nhiệt fanless ở môi trường 55°C (không khí tĩnh):**
   - Tổng công suất tải đỉnh: **~25 W** (Jetson Orin Nano Super), **~15–18 W** (CM5 + Hailo-8 — mát nhất!) hoặc **~20–22 W** (RK3588J + M.2 AI).
   - Tận dụng cơ chế **`door_inference`** sẵn có trong codebase (chỉ chạy AI khi cửa mở/có người; cửa đóng giảm về mức nghỉ) giúp công suất trung bình thực tế chỉ quanh **~8–14 W**.
   - **Bắt buộc đối với Hướng 3 (RK3588J + M.2):** Vỏ nhôm fanless phải có **2 mặt tiếp xúc nhiệt (thermal pad) riêng biệt** — 1 ép trực tiếp từ SoC RK3588J, 1 ép trực tiếp từ chip **M.2 AX8850 / Hailo-8** ra thân vỏ nhôm tản nhiệt (tránh treo PCIe/throttle khi thanh M.2 vượt 85°C trong hộp kín).
2. **Lưu trữ công nghiệp chịu ghi 24/7:**
   - Tuyệt đối không dùng thẻ nhớ microSD cho vận hành thương mại. Dùng **SSD NVMe hoặc SATA công nghiệp 256–512 GB** (chuẩn pSLC hoặc 3D TLC high-TBW, dải nhiệt `-40~85°C`) để gánh đồng thời SQLite WAL, time-series PdM, log hệ thống và ảnh sự kiện.
3. **Đóng băng OS/Kernel & Watchdog phần cứng:**
   - Bật **Hardware Watchdog Timer (WDT)** tự reset nguồn nếu OS treo; giữ cơ chế `systemd` tự khởi động lại dịch vụ sau 5 giây.
   - Đóng băng 1 bản image Linux BSP + kernel cố định (đặc biệt quan trọng khi biên dịch driver PCIe `AXCL` / `HailoRT` trên RK3588J), tắt nâng cấp kernel tự động ngoài hiện trường.

---

## 7. Ước tính BOM tổng quan cho cụm 4 thang máy (Giai đoạn 1 — COTS)

| Hạng mục | SL (4 thang) | Hướng 1: Jetson Orin Nano 8GB OEM (USD) | Hướng 2: CM5 16GB + Hailo-8 (`Seeed R2135`) (USD) | Hướng 3B: RK3588J + Hailo-8 (USD) |
|---|---:|---:|---:|---:|
| **Edge AI Box trung tâm** *(fanless 24VDC + SSD/eMMC CN)* | 1 | 460 – 580 | **430 – 585** *(sẵn vỏ CN)* | 455 – 560 |
| **Switch PoE CN + Nguồn DIN-rail 24V/48V + RS485 cách ly** | 1 bộ | 160 – 240 | 160 – 240 | 160 – 240 |
| **Camera IP PoE 1080p WDR trong cabin** | 4 | 180 – 280 | 180 – 280 | 180 – 280 |
| **Node Voice + IMU cabin (COTS: XVF3800 + PoE host + loa + IMU)** | 4 | 340 – 460 | 340 – 460 | 340 – 460 |
| **Node PdM phòng máy (cảm biến rung 1–10 kHz + nhiệt/dòng)** | 4 | 400 – 720 | 400 – 720 | 400 – 720 |
| **Tổng cộng cụm 4 thang** *(chưa gồm cầu nối cải tạo)* | | **1.540 – 2.280** | **1.510 – 2.285** | **1.535 – 2.260** |
| **Bình quân mỗi thang máy** | | **~385 – 570 / thang** | **~378 – 571 / thang** | **~384 – 565 / thang** |
| *(Tùy chọn thang cải tạo)* Cầu nối không dây / 2-wire PoE | 4 cặp | *+180 – 260* | *+180 – 260* | *+180 – 260* |

*(Ghi chú: Hướng 3A `RK3588J + AX8850` có Edge Box rẻ hơn khoảng ~50–60 USD, tổng cụm ~1.480–2.220 USD, nhưng chỉ phù hợp khi tự nhập OEM số lượng lớn từ TQ. Ở Giai đoạn 2, khi chuyển Node Voice+IMU cabin và Node PdM phòng máy sang PCB OEM của DAT Group, dự kiến giảm thêm ~30–40% chi phí phần theo từng thang.)*

---

## 8. Phân tích khả năng mua hàng, chuỗi cung ứng & RMA tại Việt Nam

Một thực tế quan trọng khi chuyển từ thiết kế trên giấy sang triển khai thương mại là **tính sẵn hàng trong nước, khả năng xuất hóa đơn VAT / CO-CQ và tốc độ bảo hành thay thế (RMA)** khi thiết bị hỏng ngoài công trình. Bảng dưới đây tổng hợp khả năng mua thực tế tại thị trường Việt Nam cho từng khối phần cứng:

### 8.1. Mức độ sẵn hàng theo từng hạng mục tại Việt Nam

| Hạng mục phần cứng | Mức độ sẵn hàng tại VN | Kênh mua thực tế tại VN / Quốc tế | VAT / CO-CQ | Thời gian giao (Lead time) & Rủi ro RMA |
|---|---|---|---|---|
| **NVIDIA Jetson Orin Nano 8GB** *(DevKit / Super Kit / SoM)* | **Rất cao (sẵn kệ)** | **Hshop.vn**, **MLAB (`mlab.com.vn`)**, **Điện tử ProE (`proe.vn`)** | Có hóa đơn VAT; B2B qua nhà phân phối có CO/CQ | **1–3 ngày** (sẵn hàng); dễ mua máy dự phòng & đổi mới |
| **Seeed reComputer Industrial J3011** *(Jetson Orin Nano 8GB fanless 24VDC)* | **Cao (đặt dự án / phân phối chính hãng)** | **EMIN Việt Nam (`emin.vn`)**, **Điện tử ProE (`proe.vn`)** | **Đầy đủ VAT + CO/CQ** theo lô dự án | **1–3 tuần** (nếu đặt lô); có pháp nhân VN hỗ trợ bảo hành |
| **Raspberry Pi 5 (16GB) + AI HAT+ (26T Hailo-8)** *(dùng cho PoC/Lab)* | **Cao** *(riêng Pi 5 16GB có đợt khan hàng theo thị trường)* | **Hshop.vn**, **MLAB (`mlab.com.vn`)**, **Điện tử ProE (`proe.vn`)** | Có hóa đơn VAT | **1–5 ngày** (`AI HAT+ 26T` ~2,4–3,8 triệu VNĐ); **chỉ dùng PoC**, không lắp tủ MRL |
| **Seeed reComputer Industrial R2135 / R2145** *(CM5 16GB + Hailo-8 fanless 24VDC)* | **Cao (đặt dự án qua ĐL Seeed VN)** | **EMIN Việt Nam (`emin.vn`)**, **Điện tử ProE (`proe.vn`)**, Mouser VN | **Đầy đủ VAT + CO/CQ** theo lô dự án | **1–3 tuần**; vòng đời hãng cam kết đến **2036**, bảo hành qua ĐL VN |
| **IPC Công nghiệp Fanless 24VDC** *(Advantech, AAEON, Cincoze, Nexcom — Jetson hoặc Intel)* | **Rất cao (phân phối B2B chính thức)** | **Advantech VN**, **IPC247**, **Icomteck**, **BrandPC VN**, **MC&TT** | **Đầy đủ VAT + CO/CQ** chuẩn hồ sơ thầu | **1–4 tuần**; bảo hành hãng 2–3 năm tại VN *(giá thường cao hơn trần 600 USD)* |
| **RK3588 bản thương mại** *(Orange Pi 5 / 5 Plus / 5 Max / 5 Ultra — 16 GB)* | **Cao (đại lý chính hãng VN)** | **Orange Pi Việt Nam (`orangepi.vn`)**, **Hshop.vn**, **ProE** | Có hóa đơn VAT, bảo hành trong nước | **1–3 ngày**; **nhưng chỉ là bản thương mại (`0~70°C`, nguồn 5V)** — dùng tốt cho PoC, không phải box công nghiệp MRL |
| **RK3588J bản công nghiệp** *(Radxa Rock 5T / Firefly EC-A3588JQ / Forlinx / Box ODM 24VDC)* | **Thấp (không sẵn bán lẻ tại VN)** | Phải **nhập khẩu B2B trực tiếp từ Trung Quốc** (Firefly, Forlinx, Allnet China, Arace Tech hoặc xưởng IPC Thâm Quyến) | Cần DAT Group đứng tên nhập khẩu chính ngạch (hoặc ủy thác XNK) để có tờ khai + CO | **2–4 tuần**; RMA phải gửi ngược sang TQ → bắt buộc dự phòng tồn kho (spare stock) 10–15% |
| **Hailo-8 / Hailo-8L M.2** *(26 TOPS / 13 TOPS)* | **Trung bình–Khá (mua được tại VN)** | **Điện tử ProE (`proe.vn`)**, **MLAB** (đặt hàng), **Mouser Việt Nam (`mouser.vn`)** | Có hóa đơn VAT / chứng từ nhập khẩu chính ngạch (Mouser/đại lý VN) | **3–10 ngày** (ProE sẵn một số mã; Mouser giao quốc tế chính ngạch ~5–10 ngày) |
| **Radxa AICore AX-M1 (Axera AX8850 M.2)** | **Rất thấp (chưa bán trực tiếp tại VN)** | Chỉ có trên **kênh quốc tế** (*Arace Tech, Allnet China, AliExpress/Taobao* hoặc đặt B2B trực tiếp Radxa/Axera) | Không có nhà phân phối nội địa cấp VAT/CO-CQ trực tiếp | **2–4 tuần**; rủi ro cao về RMA & thay thế gấp ngoài công trình |
| **Seeed ReSpeaker XMOS XVF3800** *(4-Mic Array AEC)* | **Khá (có bán tại VN)** | **Điện tử ProE (`proe.vn`)** có bản module/case sẵn; chip rời `XVF3800-QF60B` cho PCB GĐ2 đặt qua **Mouser VN** | Có VAT (ProE) / chứng từ chính ngạch (Mouser) | **2–5 ngày** (ProE) / 1–2 tuần (Mouser) |
| **Switch PoE CN, Nguồn Mean Well DIN-rail, Camera IP, Cầu nối Wi-Fi giếng thang, Eth-RS485** | **Rất cao (sẵn toàn quốc)** | Đại lý thiết bị mạng/tự động hóa VN (Teltonika, Ruijie, Hikvision, Mean Well, Waveshare tại Hshop/ProE/MLAB/IPC247) | **Đầy đủ VAT + CO/CQ** | **1–3 ngày**; bảo hành/thay thế ngay trong nước |
| **Cảm biến rung MEMS 1–10 kHz** *(công nghiệp RS485/Eth & chip rời ST IIS3DWB / ADXL1002)* | **Trung bình–Cao** | Bản công nghiệp đặt B2B qua đại lý tự động hóa VN (IFM, Banner, Advantech WISE hoặc OEM TQ); chip rời GĐ2 đặt **Mouser VN / DigiKey** | Đầy đủ VAT + CO/CQ với hãng có đại diện VN | **1–4 tuần** (hàng đặt theo thông số băng thông & chuẩn ren) |

### 8.2. Tác động thực tế đến chiến lược chọn phần cứng của DAT Group

Khi đưa yếu tố **mua hàng tại Việt Nam** vào ma trận quyết định, thứ tự ưu tiên giữa các phương án thay đổi rất rõ:

1. **Lợi thế vượt trội về mua hàng tại VN thuộc về Hướng 1 (`Jetson Orin Nano 8GB`) và Hướng 2 (`CM5 16GB + Hailo-8`):**
   - Cả 2 hướng đều mua được kit PoC ngay trong nước (`Hshop`, `MLAB`, `ProE`) và đặt box công nghiệp fanless 24 VDC hoàn chỉnh của **Seeed Studio (`J3011` / `R2135`)** qua pháp nhân Việt Nam (**EMIN / ProE**) với đầy đủ **VAT + CO/CQ** và RMA nhanh.
   - Riêng **Hướng 2 (`Seeed R2135/R2145`)** có thêm lợi thế **giá box công nghiệp sẵn vỏ đã nằm ngay dưới trần 600 USD (~430–585 USD)** kèm **16 GB RAM** (không phải tự thiết kế carrier board ngay từ lô đầu!).
2. **Cách triển khai thực tế nếu muốn theo Hướng 3B (`RK3588J + Hailo-8`) mà không bị kẹt nguồn hàng ở giai đoạn PoC:**
   - **Bước PoC ngay tại VN (giao hàng trong 2–5 ngày):** Mua **Orange Pi 5 Plus (16 GB + eMMC)** tại `orangepi.vn` / `proe.vn` *(có sẵn khe `M.2 Key M PCIe 3.0 x4` và khe `M.2 Key E PCIe 2.0 x1` + `eMMC socket` + `2× 2.5GbE`, dùng đúng SoC RK3588)* ghép với **Hailo-8 M.2** tại `proe.vn` hoặc `mouser.vn`. Toàn bộ code RKNN/MPP/RGA/HailoRT kiểm chứng trên Orange Pi 5 Plus sẽ chuyển thẳng sang box công nghiệp `RK3588J` sau này.
   - **Bước sản xuất thương mại (lô ≥ 20–50 bộ):** Khi đã chốt kiến trúc sau PoC, DAT Group nhập khẩu chính ngạch B2B lô **box công nghiệp `RK3588J` fanless 24VDC** từ nhà máy ODM TQ (Forlinx / Firefly / xưởng IPC) kèm **tồn kho dự phòng tối thiểu 10–15%**, đồng thời mua **Hailo-8 M.2** chính ngạch qua Mouser/đại lý để kiểm soát CO/CQ.
3. **Hạ bậc ưu tiên với `Axera AX8850 (Radxa AX-M1)` (Hướng 3A) cho giai đoạn đầu:**
   - Dù có hiệu năng/giá rất tốt, việc **không có bất kỳ đại lý chính thức nào tại Việt Nam** khiến `AX-M1` rủi ro cao về lead time, chứng từ thuế/hải quan và thay thế khẩn cấp khi thang máy gặp sự cố. Chỉ nên xem xét `AX-M1` ở giai đoạn quy mô lớn khi DAT Group ký hợp đồng cung ứng OEM trực tiếp với nhà sản xuất và tự quản lý kho linh kiện thay thế tại VN.

---

## 9. Kế hoạch PoC kiểm chứng 2 tuần & Tiêu chí Go/No-Go

Để bắt đầu ngay trong tuần mà **không bị chờ nhập hàng quốc tế 3–4 tuần**, khuyến nghị mua trực tiếp tại Việt Nam các bộ lab đối chứng (tổng ~650–950 USD tùy chọn 2 hay 3 bộ):
- **Bộ A (Hướng 1 — mua ngay tại Hshop / MLAB / ProE):** 1× `Jetson Orin Nano Super DevKit 8GB` (~249–300 USD tại VN) + 1× `SSD NVMe 256 GB`.
- **Bộ B (Hướng 2 — mua ngay tại Hshop / MLAB / ProE):** 1× `Raspberry Pi 5 (16 GB)` (~130–160 USD) + 1× `Raspberry Pi AI HAT+ (26 TOPS, Hailo-8)` (~100–150 USD) + `SSD USB 3.0` tạm cho lab *(mô phỏng chính xác phần mềm cho box công nghiệp `Seeed R2135/R2145`; bắt buộc test camera ở chế độ H.265)*.
- **Bộ C *(tùy chọn cho Hướng 3B)* — mua tại OrangePi.vn + ProE / Mouser VN:** 1× `Orange Pi 5 Plus (16 GB + eMMC)` + 1× `Hailo-8 M.2` *(nếu muốn đối chứng thêm trường hợp camera chỉ có H.264 hoặc cần VPU Encode/RGA)*.
- **Phụ kiện Voice test (mua ngay tại ProE):** 1× `Seeed ReSpeaker XMOS XVF3800 4-Mic Array with Case` (~50–70 USD).

### 4 bài đo bắt buộc & ngưỡng đạt (Pass criteria)

| # | Bài đo | Cách thực hiện | Ngưỡng đạt (Pass) |
|---|---|---|---|
| **1** | **Vision 4 luồng + Độ chính xác TAR/FAR** | Chạy 4 luồng RTSP 1080p@25fps đồng thời (`YOLOv5s/v8s` + `SCRFD 2.5G` + `FaceRecog` + `Liveness`), chấm trên tập mẫu People UI hiện tại *(bật H.265 cho Bộ B)* | ≥ 20 FPS/luồng ổn định; độ trễ P95 từ nhận mặt đến gửi lệnh < 250 ms; **TAR > 75–85%** (cải thiện rõ so với mốc `68,4%` trên A733 uint8), Stranger-FAR ≤ `0,25%` |
| **2** | **Voice Offline + Vision đồng thời** | Phát 2–3 luồng thoại tiếng Việt có nhiễu nền phòng máy/quạt cabin (thu qua `XVF3800`) song song 4 luồng Vision đang hoạt động | Độ trễ nhận diện lệnh tầng (từ kết thúc câu nói đến phát lệnh) **< 600 ms**; không làm tụt FPS Vision quá 10%; CPU 4 nhân của Pi 5/CM5 không bão hòa 100% |
| **3** | **Soak test 24 giờ (All-in-one + PdM)** | Chạy liên tục 24h: 4× Vision + 4× Voice + giả lập 4× PdM (FFT 10 kHz theo chu kỳ chuyến) + IoT Core + Embody Edge + DB; kèm kịch bản rút/cắm lại mạng camera & nguồn | RAM đỉnh **< 75%** tổng RAM (không OOM, không memory leak tăng dần); driver PCIe/NPU không treo; tự phục hồi 100% sau mất kết nối |
| **4** | **Kiểm chứng nhiệt Fanless tại 55°C** | Đặt box mẫu công nghiệp (`Seeed J3011`, `Seeed R2135` hoặc box `RK3588J`) trong buồng nhiệt 50–55°C (không khí tĩnh), chạy tải mô phỏng giờ cao điểm liên tục 4 giờ | Nhiệt độ SoC **< 85°C**, chip M.2 AI **< 80°C**, SSD NVMe **< 70°C**, không bị thermal throttling giảm FPS dưới ngưỡng bài 1 |

### Nguyên tắc ra quyết định sau PoC
- **Chọn Hướng 2 (`Seeed reComputer Industrial R2135/R2145` — CM5 16GB + Hailo-8 26T)** nếu bài test #1 và #2 đạt ngưỡng với camera **H.265** và CPU 4×A76 còn dư tải — đây là phương án **cân bằng nhất: sẵn box công nghiệp 24 VDC dưới 600 USD ngay từ lô đầu, dư 16 GB RAM, cài Hailo-8 cực dễ và mua chính ngạch tại Việt Nam**.
- **Chọn Hướng 1 (`Jetson Orin Nano 8GB` — Pilot `Seeed J3011` → OEM fanless < 600 USD)** nếu cần hỗ trợ cả camera **H.264 cũ**, cần chạy các model Transformer/ASR nặng trên CUDA và bài test #3 chứng minh tầng DB tinh gọn (bỏ MongoDB) chạy an toàn **< 5,8 GB / 8 GB RAM**.
- **Chọn Hướng 3B (`RK3588J 16GB ODM + Hailo-8 M.2`)** nếu bắt buộc vừa cần **16 GB RAM**, vừa cần **giải mã H.264 + mã hóa video cứng (VPU Encode) + CPU 8 nhân**, và DAT Group sẵn sàng nhập khẩu B2B lô box `RK3588J` từ TQ kèm 10–15% tồn kho RMA.
- **Chỉ xem xét Hướng 3A (`RK3588J + Axera AX8850`)** ở quy mô sản xuất lớn khi DAT Group làm việc OEM trực tiếp với nhà máy TQ và tự chủ hoàn toàn kho linh kiện thay thế tại Việt Nam.
