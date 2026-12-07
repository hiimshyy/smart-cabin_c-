// SOS-1 pet-alone rule (PET-R1..R3) wired exactly like main.cpp: counter ->
// guard -> rule. No NPU: synthetic detections with steady-clock timestamps.

#include "occupancy_guard.h"
#include "pet_alone_rule.h"
#include "sos_event.h"

#include <cstdio>
#include <string>
#include <utility>
#include <vector>

static int checks = 0;
static int failed = 0;

#define CHECK(condition, message)                                                                  \
    do {                                                                                           \
        ++checks;                                                                                  \
        if (!(condition)) {                                                                        \
            ++failed;                                                                              \
            std::printf("  FAIL: %s (line %d)\n", message, __LINE__);                              \
        }                                                                                          \
    } while (0)

static constexpr int COCO_CAT = 15;
static constexpr int COCO_DOG = 16;

static OccupancyConfig make_config() {
    OccupancyConfig config;
    CountingZone    zone;
    zone.name    = "door";
    zone.polygon = {{0.30f, 0.40f}, {0.70f, 0.40f}, {0.70f, 0.60f}, {0.30f, 0.60f}};
    zone.inside_direction_degrees  = 90.0f;
    zone.min_crossing_displacement = 0.0f;
    config.zones.push_back(std::move(zone));
    return config;
}

static TrackView person_track(int id, float center_x, float foot_y) {
    TrackView view;
    view.id    = id;
    view.state = ByteTrackState::Tracked;
    view.box   = {(center_x - 0.05f) * 640.0f, (foot_y - 0.16f) * 480.0f,
                  (center_x + 0.05f) * 640.0f, foot_y * 480.0f};
    return view;
}

struct Animal {
    int   cls;
    float foot_y; // normalized; > 0.6 = inside the cabin, < 0.4 = corridor
    float score = 0.9f;
};

static OccupancyState state_of(int count, OccupancyConfidence confidence) {
    OccupancyState state;
    state.count      = count;
    state.confidence = confidence;
    return state;
}

struct Sim {
    OccupancyCounter counter;
    OccupancyGuard   guard;
    PetAloneRule     rule;
    SosEventQueue    queue{32};
    double           ts = 0.0;
    std::vector<SosEvent> all;

    explicit Sim(OccupancyState initial, PetAloneConfig pet = {}, OccupancyGuardConfig occ = {})
        : counter(make_config(), initial, {}, {}, OccupancyLimits{14}), guard(occ),
          rule(pet, occ.empty_max_gap_ms, 2) {}

    // One YOLO run. Returns the events it produced.
    std::vector<SosEvent> step(double dt_ms, const std::vector<Animal>& animals = {},
                               const std::vector<TrackView>& persons = {}, int person_dets = 0,
                               bool door_open = false, bool frame_valid = true) {
        ts += dt_ms;
        std::vector<SosEvent> events;
        if (!frame_valid) {
            counter.update({}, 0, 0, ts, false, false);
            guard.on_no_frame(ts);
            PetObservation outage;
            outage.ts_ms       = ts;
            outage.frame_valid = false;
            rule.update(outage);
            return events;
        }
        counter.update(persons, 640, 480, ts, true, false);
        PersonObservation person_obs;
        person_obs.ts_ms            = ts;
        person_obs.confirmed_tracks = static_cast<int>(persons.size());
        person_obs.person_dets      = person_dets;
        person_obs.door             = door_open ? GuardDoorState::Open : GuardDoorState::Closed;
        guard.on_yolo_run(counter, person_obs);

        PetObservation obs;
        obs.ts_ms           = ts;
        obs.persons_visible = static_cast<int>(persons.size());
        obs.person_dets     = person_dets;
        obs.count           = counter.count();
        obs.count_certain   = counter.confidence() == OccupancyConfidence::Certain;
        obs.drift_suspect   = counter.drift_suspect();
        for (const Animal& animal : animals) {
            const BoxF box{0.45f * 640, (animal.foot_y - 0.15f) * 480, 0.55f * 640,
                           animal.foot_y * 480};
            if (!counter.box_foot_in_cabin(box, 640, 480)) continue;
            if (animal.cls == COCO_DOG) ++obs.dogs_in_cabin;
            if (animal.cls == COCO_CAT) ++obs.cats_in_cabin;
            if (animal.score > obs.best_score) obs.best_score = animal.score;
        }
        events = rule.update(obs);
        for (const SosEvent& event : events) {
            queue.push(event);
            all.push_back(event);
        }
        return events;
    }

    int starts() const {
        int n = 0;
        for (const SosEvent& event : all) n += event.phase == SosEventPhase::Start ? 1 : 0;
        return n;
    }
    int ends() const {
        int n = 0;
        for (const SosEvent& event : all) n += event.phase == SosEventPhase::End ? 1 : 0;
        return n;
    }
    // Timestamp of the n-th (0-based) event of a phase, -1 if none.
    double event_ts(SosEventPhase phase, int n) const {
        int seen = 0;
        for (const SosEvent& event : all) {
            if (event.phase != phase) continue;
            if (seen++ == n) return event.ts_ms;
        }
        return -1.0;
    }
};

// UT-PET-1: dog, nobody, count 0, 12 s => exactly one Start near 10 s; End 5 s
// after the dog is gone; nothing more afterwards.
static void test_dog_alone_start_and_end() {
    std::printf("test_dog_alone_start_and_end\n");
    Sim sim(state_of(0, OccupancyConfidence::Certain));
    const std::vector<Animal> dog{{COCO_DOG, 0.80f}};
    for (int i = 0; i < 60; ++i) sim.step(200.0, dog); // 12 s at 5 Hz
    CHECK(sim.starts() == 1 && sim.ends() == 0, "UT-PET-1: exactly one Start in 12 s");
    const double start_ts = sim.event_ts(SosEventPhase::Start, 0);
    CHECK(start_ts >= 10000.0 && start_ts <= 11000.0, "UT-PET-1: Start about 10 s in");
    CHECK(sim.all.front().type == SosEventType::PetAlone && sim.all.front().cabin_id == 2 &&
              sim.all.front().species == "dog",
          "event carries type, cabin id and species only");

    const double last_seen = sim.ts;
    for (int i = 0; i < 40; ++i) sim.step(200.0); // dog gone
    const double end_ts = sim.event_ts(SosEventPhase::End, 0);
    CHECK(sim.ends() == 1 && end_ts - last_seen >= 5000.0 && end_ts - last_seen <= 5400.0,
          "UT-PET-1: End 5 s after the dog disappears");
    CHECK(sim.all.back().duration_ms > 0, "End carries the episode duration");
    CHECK(sim.starts() == 1 && sim.ends() == 1, "exactly one Start and one End per episode");
}

// UT-PET-2: a visible person => no Start.
static void test_person_present_no_start() {
    std::printf("test_person_present_no_start\n");
    Sim sim(state_of(0, OccupancyConfidence::Certain));
    const std::vector<Animal>    dog{{COCO_DOG, 0.80f}};
    const std::vector<TrackView> owner{person_track(1, 0.40f, 0.80f)};
    for (int i = 0; i < 150; ++i) sim.step(200.0, dog, owner); // 30 s
    CHECK(sim.starts() == 0, "UT-PET-2: dog + visible person never starts");
    Sim detections(state_of(0, OccupancyConfidence::Certain));
    for (int i = 0; i < 150; ++i) detections.step(200.0, dog, {}, /*person_dets=*/1);
    CHECK(detections.starts() == 0, "a person detection >= person_thr also blocks");
}

// UT-PET-3: count 1 but nobody visible => wait for the 20 s reconcile, then 10 s.
static void test_count_nonzero_waits_for_reconcile() {
    std::printf("test_count_nonzero_waits_for_reconcile\n");
    Sim sim(state_of(1, OccupancyConfidence::Certain));
    const std::vector<Animal> dog{{COCO_DOG, 0.80f}};
    double                    reconcile_ts = -1.0;
    for (int i = 0; i < 45 && sim.starts() == 0; ++i) {
        sim.step(1000.0, dog);
        if (reconcile_ts < 0.0 && sim.counter.count() == 0) reconcile_ts = sim.ts;
    }
    CHECK(sim.starts() == 1, "UT-PET-3: a Start happens once the count is reconciled");
    CHECK(reconcile_ts >= 20000.0 && reconcile_ts <= 22000.0,
          "UT-PET-3: the reconcile takes about 20 s");
    const double start_ts = sim.event_ts(SosEventPhase::Start, 0);
    CHECK(start_ts - reconcile_ts >= 10000.0 && start_ts - reconcile_ts <= 11000.0,
          "UT-PET-3: Start about 10 s after the reconcile");
    CHECK(start_ts >= 30000.0, "UT-PET-3: no Start before 30 s");
}

// UT-PET-4: dog in the corridor seen through the open door.
static void test_corridor_animal_ignored() {
    std::printf("test_corridor_animal_ignored\n");
    Sim sim(state_of(0, OccupancyConfidence::Certain));
    const std::vector<Animal> corridor_dog{{COCO_DOG, 0.25f}};
    for (int i = 0; i < 150; ++i) sim.step(200.0, corridor_dog, {}, 0, /*door_open=*/true);
    CHECK(sim.starts() == 0 && !sim.rule.animal_present(),
          "UT-PET-4: a dog in the corridor (side -1) never counts");
}

// UT-PET-5: detector flicker 2 of every 5 runs.
static void test_flicker_does_not_enable_animal_present() {
    std::printf("test_flicker_does_not_enable_animal_present\n");
    Sim sim(state_of(0, OccupancyConfidence::Certain));
    const std::vector<Animal> dog{{COCO_DOG, 0.80f}};
    bool                      ever_present = false;
    for (int i = 0; i < 120; ++i) {
        const int phase = i % 5;
        sim.step(1000.0, (phase == 0 || phase == 2) ? dog : std::vector<Animal>{});
        ever_present = ever_present || sim.rule.animal_present();
    }
    CHECK(!ever_present && sim.starts() == 0, "UT-PET-5: 2/5 hits never turn animal_present on");

    Sim steady(state_of(0, OccupancyConfidence::Certain));
    for (int i = 0; i < 3; ++i) steady.step(1000.0, dog);
    CHECK(steady.rule.animal_present(), "3 hits in the window turn animal_present on");
}

// UT-PET-6: a 3 s YOLO gap during the hold defers the Start.
static void test_yolo_gap_defers_start() {
    std::printf("test_yolo_gap_defers_start\n");
    Sim sim(state_of(0, OccupancyConfidence::Certain));
    const std::vector<Animal> dog{{COCO_DOG, 0.80f}};
    for (int i = 0; i < 6; ++i) sim.step(1000.0, dog); // 6 s of hold so far
    sim.step(3000.0, dog);                              // gap of 3 s
    const double gap_ts = sim.ts;
    CHECK(sim.starts() == 0, "UT-PET-6: the gap run itself does not Start");
    for (int i = 0; i < 15 && sim.starts() == 0; ++i) sim.step(1000.0, dog);
    const double start_ts = sim.event_ts(SosEventPhase::Start, 0);
    CHECK(sim.starts() == 1 && start_ts - gap_ts >= 10000.0,
          "UT-PET-6: the hold restarts after the gap, so no premature Start");
}

// PET-R2.4: an RTSP outage defers the rule; an open episode survives it.
static void test_outage_defers_and_keeps_episode() {
    std::printf("test_outage_defers_and_keeps_episode\n");
    const std::vector<Animal> dog{{COCO_DOG, 0.80f}};
    Sim                       before(state_of(0, OccupancyConfidence::Certain));
    for (int i = 0; i < 8; ++i) before.step(1000.0, dog);
    for (int i = 0; i < 20; ++i) before.step(1000.0, dog, {}, 0, false, /*frame_valid=*/false);
    CHECK(before.starts() == 0, "no Start during an outage");
    // The outage left the count Uncertain: 20 s visually empty restore it, then
    // the 10 s hold runs.
    for (int i = 0; i < 45; ++i) before.step(1000.0, dog);
    CHECK(before.starts() == 1, "the Start happens once frames, certainty and the hold are back");

    Sim open(state_of(0, OccupancyConfidence::Certain));
    for (int i = 0; i < 15; ++i) open.step(1000.0, dog);
    CHECK(open.starts() == 1, "setup: episode open");
    for (int i = 0; i < 30; ++i) open.step(1000.0, dog, {}, 0, false, false);
    CHECK(open.ends() == 0, "an outage does not close the episode");
    for (int i = 0; i < 40; ++i) open.step(1000.0, dog);
    CHECK(open.starts() == 1 && open.ends() == 0,
          "same single episode after recovery, although the count was Uncertain for 20 s");
}

// PET-R3: the owner returning ends the episode; cooldown blocks an immediate restart.
static void test_end_on_person_and_cooldown() {
    std::printf("test_end_on_person_and_cooldown\n");
    Sim sim(state_of(0, OccupancyConfidence::Certain));
    const std::vector<Animal> dog{{COCO_DOG, 0.80f}};
    for (int i = 0; i < 15; ++i) sim.step(1000.0, dog);
    CHECK(sim.starts() == 1, "setup: episode open");
    const std::vector<TrackView> owner{person_track(1, 0.40f, 0.85f)};
    for (int i = 0; i < 8; ++i) sim.step(1000.0, dog, owner);
    CHECK(sim.ends() == 1, "a person present for >= 5 s ends the episode");
    const double end_ts = sim.event_ts(SosEventPhase::End, 0);

    // Owner leaves; the dog stays. Nothing may Start until 30 s after End.
    for (int i = 0; i < 90; ++i) sim.step(1000.0, dog);
    const double second_start = sim.event_ts(SosEventPhase::Start, 1);
    CHECK(sim.starts() == 2 && second_start - end_ts >= 30000.0,
          "cooldown: the next episode starts no earlier than 30 s after End");
}

// A brief owner glimpse (< 5 s) does not split the episode.
static void test_short_glimpse_keeps_episode() {
    std::printf("test_short_glimpse_keeps_episode\n");
    Sim sim(state_of(0, OccupancyConfidence::Certain));
    const std::vector<Animal> dog{{COCO_DOG, 0.80f}};
    for (int i = 0; i < 15; ++i) sim.step(1000.0, dog);
    for (int i = 0; i < 3; ++i) sim.step(1000.0, dog, {}, /*person_dets=*/1);
    for (int i = 0; i < 20; ++i) sim.step(1000.0, dog);
    CHECK(sim.starts() == 1 && sim.ends() == 0, "3 s glimpse neither ends nor restarts");
}

// require_certain_count: Uncertain / drift_suspect counts never start the rule.
static void test_certain_count_required() {
    std::printf("test_certain_count_required\n");
    const std::vector<Animal> dog{{COCO_DOG, 0.80f}};

    // 0/Uncertain is first recovered by the visual-empty reconcile (20 s), so
    // the Start waits for it instead of trusting an uncertain zero.
    Sim uncertain(state_of(0, OccupancyConfidence::Uncertain));
    double reconcile_ts = -1.0;
    for (int i = 0; i < 45 && uncertain.starts() == 0; ++i) {
        uncertain.step(1000.0, dog);
        if (reconcile_ts < 0.0 && uncertain.counter.confidence() == OccupancyConfidence::Certain) {
            reconcile_ts = uncertain.ts;
        }
    }
    CHECK(uncertain.starts() == 1 && uncertain.event_ts(SosEventPhase::Start, 0) >= 30000.0,
          "0/Uncertain: Start only after the reconcile restored certainty");

    PetAloneConfig relaxed;
    relaxed.require_certain_count = false;
    Sim loose(state_of(0, OccupancyConfidence::Uncertain), relaxed);
    for (int i = 0; i < 15; ++i) loose.step(1000.0, dog);
    CHECK(loose.starts() == 1 && loose.event_ts(SosEventPhase::Start, 0) < 15000.0,
          "require_certain_count=false starts on the uncertain zero (config switch)");

    PetObservation drift;
    drift.ts_ms         = 1000.0;
    drift.dogs_in_cabin = 1;
    drift.best_score    = 0.9f;
    drift.drift_suspect = true;
    PetAloneRule rule(PetAloneConfig{}, 1500.0, 2);
    bool         started = false;
    for (int i = 0; i < 40; ++i) {
        drift.ts_ms = 1000.0 * (i + 1);
        started     = started || !rule.update(drift).empty();
    }
    CHECK(!started, "drift_suspect blocks the rule");
}

// Species label and PET-R3.1 queue behaviour.
static void test_species_and_queue() {
    std::printf("test_species_and_queue\n");
    Sim both(state_of(0, OccupancyConfidence::Certain));
    const std::vector<Animal> pair{{COCO_DOG, 0.80f}, {COCO_CAT, 0.75f}};
    for (int i = 0; i < 15; ++i) both.step(1000.0, pair);
    CHECK(both.starts() == 1 && both.all.front().species == "cat_dog", "dog + cat => cat_dog");

    Sim cat(state_of(0, OccupancyConfidence::Certain));
    const std::vector<Animal> kitten{{COCO_CAT, 0.85f}};
    for (int i = 0; i < 15; ++i) cat.step(1000.0, kitten);
    CHECK(cat.all.front().species == "cat", "cat only => cat");

    SosEventQueue queue(3);
    for (int i = 0; i < 5; ++i) {
        SosEvent event;
        event.ts_ms = i;
        queue.push(event);
    }
    SosEvent out;
    CHECK(queue.size() == 3 && queue.dropped() == 2 && queue.pop(out) && out.ts_ms == 2.0,
          "bounded queue drops the oldest");
    CHECK(SosEventQueue(0).capacity() == 1, "capacity is at least 1");
}

// QA P1: the species is never invented and a Start needs a sighting in the same run.
static void test_species_and_start_need_a_current_sighting() {
    std::printf("test_species_and_start_need_a_current_sighting\n");
    // A cat seen for 9 s at 5 Hz, then gone. animal_present stays up for 5 s after the last
    // sighting while the 5-run window (1 s) is already empty, so the old code Started when the
    // 10 s hold elapsed with nothing in view and reported species "dog" for a cat.
    Sim sim(state_of(0, OccupancyConfidence::Certain));
    const std::vector<Animal> cat{{COCO_CAT, 0.80f}};
    for (int i = 0; i < 45; ++i) sim.step(200.0, cat);       // t = 0.2..9 s: the cat is there
    for (int i = 0; i < 25; ++i) sim.step(200.0);            // t = 9.2..14 s: gone, hold elapses at ~10.6 s
    CHECK(sim.starts() == 0, "QA: no Start while the animal is not in the current run");
    for (const SosEvent& event : sim.all) {
        CHECK(event.species != "dog", "QA: a cat is never reported as a dog");
    }

    // If the cat comes back before animal_present drops, the Start comes with that sighting.
    Sim back(state_of(0, OccupancyConfidence::Certain));
    for (int i = 0; i < 4; ++i) back.step(1000.0, cat);
    for (int i = 0; i < 6; ++i) back.step(1000.0);           // 6 s without it: present dropped at 5 s
    CHECK(back.starts() == 0, "setup: nothing started while the cat was away");
    for (int i = 0; i < 14; ++i) back.step(1000.0, cat);
    CHECK(back.starts() == 1 && back.all.front().species == "cat",
          "QA: after a fresh hold with the cat in view the Start says cat");

    // Sighting present at the moment of the Start: species and score come from it.
    Sim steady(state_of(0, OccupancyConfidence::Certain));
    const std::vector<Animal> kitten{{COCO_CAT, 0.70f}};
    for (int i = 0; i < 16; ++i) steady.step(1000.0, kitten);
    CHECK(steady.starts() == 1 && steady.all.front().species == "cat", "a steady cat starts as cat");

    // Flicker: a missed run exactly at the hold boundary only delays the Start by a run.
    Sim flicker(state_of(0, OccupancyConfidence::Certain));
    const std::vector<Animal> dog{{COCO_DOG, 0.80f}};
    for (int i = 0; i < 40; ++i) {
        // miss the 13th run, the first one on which the 10 s hold (from the 3rd sighting) has elapsed
        flicker.step(1000.0, i == 12 ? std::vector<Animal>{} : dog);
    }
    CHECK(flicker.starts() == 1, "a single missed run does not cancel the Start");
    CHECK(flicker.event_ts(SosEventPhase::Start, 0) >= 14000.0,
          "QA: the Start was held back to the next run with a sighting");
}

// Queue contract: drain + counters (QA P1, the bounded queue has a metric and a consumer hook).
static void test_queue_drain_and_stats() {
    std::printf("test_queue_drain_and_stats\n");
    SosEventQueue queue(3);
    for (int i = 0; i < 5; ++i) {
        SosEvent event;
        event.ts_ms = i;
        queue.push(event);
    }
    SosEventQueueStats stats = queue.stats();
    CHECK(stats.pushed == 5 && stats.dropped == 2 && stats.size == 3 && stats.popped == 0,
          "QA: pushed/dropped/size are observable");
    std::vector<SosEvent> out;
    CHECK(queue.drain(out) == 3 && out.size() == 3 && out.front().ts_ms == 2.0 && out.back().ts_ms == 4.0,
          "drain hands over everything, oldest first");
    stats = queue.stats();
    CHECK(stats.popped == 3 && stats.size == 0 && stats.pushed == stats.popped + stats.dropped + stats.size,
          "pushed == popped + dropped + size");
    CHECK(queue.drain(out) == 0, "draining an empty queue is a no-op");
}

// Config switch: pet rule thresholds come from PetAloneConfig, none hard-coded.
static void test_config_drives_thresholds() {
    std::printf("test_config_drives_thresholds\n");
    PetAloneConfig fast;
    fast.alone_hold_s = 4.0;
    Sim sim(state_of(0, OccupancyConfidence::Certain), fast);
    const std::vector<Animal> dog{{COCO_DOG, 0.80f}};
    for (int i = 0; i < 12; ++i) sim.step(1000.0, dog);
    const double start_ts = sim.event_ts(SosEventPhase::Start, 0);
    CHECK(sim.starts() == 1 && start_ts >= 6000.0 && start_ts <= 7000.0,
          "alone_hold_s=4 starts about 4 s after animal_present");
}

int main() {
    test_dog_alone_start_and_end();
    test_person_present_no_start();
    test_count_nonzero_waits_for_reconcile();
    test_corridor_animal_ignored();
    test_flicker_does_not_enable_animal_present();
    test_yolo_gap_defers_start();
    test_outage_defers_and_keeps_episode();
    test_end_on_person_and_cooldown();
    test_short_glimpse_keeps_episode();
    test_certain_count_required();
    test_species_and_queue();
    test_config_drives_thresholds();
    test_species_and_start_need_a_current_sighting();
    test_queue_drain_and_stats();
    std::printf("\n[test_pet_alone_rule] %d checks, %d failed\n", checks, failed);
    return failed ? 1 : 0;
}
