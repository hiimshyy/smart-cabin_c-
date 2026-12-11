#include "door_inference.h"

#include <cstdio>

static int checks = 0, failed = 0;
#define CHECK(c, m) do { ++checks; if (!(c)) { ++failed; std::printf("FAIL: %s\n", m); } } while (0)

int main() {
    DoorInferenceScheduler scheduler;
    auto initial_unknown = scheduler.plan(0, decode_door_register(0, true), {});
    CHECK(initial_unknown.state == DoorInferenceState::Degraded && initial_unknown.run_person,
          "zero door bits before a known transition use fallback scan");
    const auto closed = decode_door_register(1u << 6, true);
    auto plan = scheduler.plan(1, closed, {});
    CHECK(plan.state == DoorInferenceState::Idle && !plan.run_person && !plan.run_face,
          "closed empty cabin skips every model");

    const auto open = decode_door_register(1u << 5, true);
    plan = scheduler.plan(10, open, {});
    CHECK(plan.state == DoorInferenceState::DoorOpen && plan.run_person && !plan.run_face,
          "door opening wakes YOLO immediately without SCRFD");
    CHECK(scheduler.face_after_person(10, {1, 1, 1}),
          "newly confirmed person permits SCRFD in the same frame");
    plan = scheduler.plan(30, open, {1, 1, 1});
    CHECK(!plan.run_person && !plan.run_face, "deadlines cap repeated NPU runs");
    plan = scheduler.plan(110, open, {1, 1, 1});
    CHECK(plan.run_person && plan.run_face, "active person runs both stages when due");
    plan = scheduler.plan(220, open, {1, 1, 0});
    CHECK(!plan.run_face, "confirmed identity stops face detection");

    plan = scheduler.plan(300, closed, {1, 1, 0});
    CHECK(plan.state == DoorInferenceState::Occupied && plan.run_person,
          "closing door retains person tracking while occupied");
    plan = scheduler.plan(500, closed, {});
    CHECK(plan.state == DoorInferenceState::EmptyGrace && plan.run_person,
          "empty grace watches for a returning passenger");
    plan = scheduler.plan(3400, closed, {});
    CHECK(plan.state == DoorInferenceState::Idle && !plan.run_person,
          "idle after grace skips YOLO");

    // OCC-R9: opt-in low-rate YOLO while Idle; SCRFD never runs in Idle.
    {
        DoorInferenceScheduler idle;
        idle.set_idle_person_interval_ms(1000.0);
        auto idle_plan = idle.plan(0, decode_door_register(1u << 6, true), {});
        CHECK(idle_plan.state == DoorInferenceState::Idle && idle_plan.run_person &&
                  !idle_plan.run_face,
              "Idle with an interval runs YOLO immediately on entry, without SCRFD");
        idle_plan = idle.plan(10, closed, {});
        CHECK(!idle_plan.run_person, "no second YOLO run before the interval elapses");
        int person_runs = 0;
        for (double t = 20.0; t < 10000.0; t += 66.0) {
            idle_plan = idle.plan(t, closed, {});
            if (idle_plan.run_person) ++person_runs;
            CHECK(!idle_plan.run_face, "Idle never runs SCRFD");
        }
        CHECK(person_runs >= 9 && person_runs <= 10, "Idle YOLO runs once per interval (~1 Hz)");
        // A tracked person ends Idle and the normal cadence resumes.
        idle_plan = idle.plan(11000.0, closed, {1, 1, 1});
        CHECK(idle_plan.state == DoorInferenceState::Occupied && idle_plan.run_person,
              "a person leaves Idle for Occupied");
        // Interval 0 keeps the legacy behaviour.
        DoorInferenceScheduler legacy_idle;
        legacy_idle.set_idle_person_interval_ms(0.0);
        legacy_idle.plan(0, decode_door_register(1u << 6, true), {});
        bool legacy_ran = false;
        for (double t = 10.0; t < 10000.0; t += 66.0) {
            legacy_ran = legacy_ran || legacy_idle.plan(t, closed, {}).run_person;
        }
        CHECK(!legacy_ran, "interval 0 keeps Idle YOLO off");
    }

    plan = scheduler.plan(3500, decode_door_register(0, false), {});
    CHECK(plan.state == DoorInferenceState::Degraded && plan.run_person,
          "lost door data starts sparse fallback scan");
    CHECK(!decode_door_register((1u << 5) | (1u << 6), true).fresh,
          "contradictory door bits are not accepted as fresh");
    CHECK(scheduler.face_after_person(3500, {1, 1, 1}),
          "fallback scan finding a person runs face detection immediately");
    plan = scheduler.plan(3600, decode_door_register(0, false), {1, 1, 1});
    CHECK(plan.run_person && plan.run_face,
          "unresolved person accelerates fallback YOLO cadence");

    std::printf("[test_door_inference] %d checks, %d failed\n", checks, failed);
    return failed ? 1 : 0;
}
