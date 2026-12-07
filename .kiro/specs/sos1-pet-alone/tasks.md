# Implementation Plan: SOS-1 thú cưng một mình (sos1-pet-alone)

Yêu cầu: [requirements.md](requirements.md) · Thiết kế: [design.md](design.md) · Bộ đếm: [../cabin-occupancy/requirements.md](../cabin-occupancy/requirements.md)

## Tasks

- [x] 1. `src/sos_event.h`: `SosEvent`, `SosEventQueue` bounded drop-oldest.
- [x] 2. `src/sos1_config.*` + `config/sos1_pet_alone.json` + `tests/test_sos1_config.cpp` (JSON không lệch mặc định).
- [x] 3. OCC-R7/R10 trong `occupancy_counter`/`occupancy_state` (trần, restore, `drift_suspect`, diagnostics, lý do Uncertain).
- [x] 4. OCC-R8/R11: `src/occupancy_guard.*` + `tests/test_occupancy_guard.cpp` (UT-OCC-1, 5, 6, 7).
- [x] 5. OCC-R9: `DoorInferenceScheduler::set_idle_person_interval_ms()` + test.
- [x] 6. PET-R1..R3: `src/pet_alone_rule.*` + `tests/test_pet_alone_rule.cpp` (UT-PET-1..6 và các ca outage, cooldown, species).
- [x] 7. PET-R4: `--sos1-config`, `--pet-alone-hold-s`, `--pet-alone-enable`, `env.sh`, `Makefile`, `tests/run_tests.sh`.
- [x] 8. Tích hợp `main.cpp` (kiểm tra bằng `g++ -fsyntax-only` với stub SDK; chưa build/chạy trên board).
- [ ] 9. Board: AC-OCC-1..5, AC-PET-1..4 (QA + anh Sỹ). **Chưa có bằng chứng trên board.**
