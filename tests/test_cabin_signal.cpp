// SOS-2 cabin signal: register 8480 of the primary slave, aged by 8480 only.
// QA re-review P0: another register arriving must not refresh a stale 8480.

#include "cabin_signal.h"

#include <cstdio>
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

static constexpr int           PRIMARY    = 2;
static constexpr std::uint64_t S          = 7; // the Socket.IO session of the tests
static constexpr std::uint16_t STOPPED    = 0;
static constexpr std::uint16_t RUN_BIT    = 1u << 2;
static constexpr std::uint16_t UP_BIT     = 1u << 0;
static constexpr std::uint16_t DOWN_BIT   = 1u << 1;

static std::vector<RegisterValueEntry> entry(int slave, int reg, std::uint16_t value) {
    RegisterValueEntry e;
    e.slave = slave;
    e.reg   = reg;
    e.value = value;
    return {e};
}

int main() {
    // running = running || up || down.
    {
        CabinStatusSignal s(PRIMARY, 10000.0);
        CHECK(!s.signals(0.0, true, S).valid, "nothing received yet: no signal");
        s.on_registers(entry(PRIMARY, ElevatorReg::STATUS, RUN_BIT), 1000.0, S, S);
        CHECK(s.signals(1500.0, true, S).valid && s.signals(1500.0, true, S).running, "running bit");
        s.on_registers(entry(PRIMARY, ElevatorReg::STATUS, UP_BIT), 2000.0, S, S);
        CHECK(s.signals(2100.0, true, S).running, "up bit counts as running");
        s.on_registers(entry(PRIMARY, ElevatorReg::STATUS, DOWN_BIT), 3000.0, S, S);
        CHECK(s.signals(3100.0, true, S).running, "down bit counts as running");
        s.on_registers(entry(PRIMARY, ElevatorReg::STATUS, STOPPED), 4000.0, S, S);
        CHECK(s.signals(4100.0, true, S).valid && !s.signals(4100.0, true, S).running, "stopped");
    }
    // The QA case: a cached 8480 must age out even while other registers keep arriving.
    {
        CabinStatusSignal s(PRIMARY, 10000.0);
        s.on_registers(entry(PRIMARY, ElevatorReg::STATUS, STOPPED), 1000.0, S, S);
        for (double t = 2000.0; t <= 30000.0; t += 1000.0) {
            s.on_registers(entry(PRIMARY, ElevatorReg::FLOOR, 5), t, S, S);
            s.on_registers(entry(PRIMARY, ElevatorReg::DOOR_OUTPUT, 0), t, S, S);
        }
        CHECK(s.signals(10500.0, true, S).valid, "8480 is still fresh 9.5 s after it arrived");
        CHECK(!s.signals(30000.0, true, S).valid,
              "QA: 8480 is 29 s old; floor/door registers did not refresh it");
        CHECK(s.last_status_ms() == 1000.0, "the age is the age of the last 8480");
    }
    // Another cabin's 8480 is not ours.
    {
        CabinStatusSignal s(PRIMARY, 10000.0);
        s.on_registers(entry(PRIMARY + 1, ElevatorReg::STATUS, RUN_BIT), 1000.0, S, S);
        CHECK(!s.signals(1100.0, true, S).valid, "8480 of the other slave is ignored");
    }
    // Several entries in one message: only the primary 8480 is used.
    {
        CabinStatusSignal s(PRIMARY, 10000.0);
        std::vector<RegisterValueEntry> mixed = entry(PRIMARY, ElevatorReg::FLOOR, 7);
        const auto                      other = entry(PRIMARY + 1, ElevatorReg::STATUS, RUN_BIT);
        const auto                      mine  = entry(PRIMARY, ElevatorReg::STATUS, RUN_BIT);
        mixed.insert(mixed.end(), other.begin(), other.end());
        mixed.insert(mixed.end(), mine.begin(), mine.end());
        s.on_registers(mixed, 500.0, S, S);
        CHECK(s.signals(600.0, true, S).valid && s.signals(600.0, true, S).running, "picked the right entry");
    }
    // Link down / reset.
    {
        CabinStatusSignal s(PRIMARY, 10000.0);
        s.on_registers(entry(PRIMARY, ElevatorReg::STATUS, RUN_BIT), 1000.0, S, S);
        CHECK(!s.signals(1100.0, /*link_up=*/false, S).valid, "link down: no signal");
        s.reset();
        CHECK(!s.signals(1100.0, true, S).valid, "reset forgets the cached value");
    }
    // An older message that arrives late does not overwrite a newer value; a message stamped
    // a moment after `now` (another thread) counts as fresh, not as invalid.
    {
        CabinStatusSignal s(PRIMARY, 10000.0);
        s.on_registers(entry(PRIMARY, ElevatorReg::STATUS, STOPPED), 5000.0, S, S);
        s.on_registers(entry(PRIMARY, ElevatorReg::STATUS, RUN_BIT), 4000.0, S, S);
        CHECK(!s.signals(5100.0, true, S).running, "out-of-order older value ignored");
        CHECK(s.signals(4999.0, true, S).valid, "a value stamped slightly after now is fresh");
    }
    // QA round 3: the cached 8480 belongs to the session it arrived in.
    {
        CabinStatusSignal s(PRIMARY, 10000.0);
        s.on_registers(entry(PRIMARY, ElevatorReg::STATUS, RUN_BIT), 1000.0, S, S);
        CHECK(s.signals(1100.0, true, S).running, "same session: valid");
        CHECK(!s.signals(1100.0, true, S + 1).valid,
              "QA round 3: after a reconnect (new session) the old 8480 is not trusted, even 0.1 s later");
        CHECK(!s.signals(1100.0, true, 0).valid, "session 0 (never connected) is never valid");
        // A packet that sat in the inbox across the reconnect is dropped.
        s.on_registers(entry(PRIMARY, ElevatorReg::STATUS, STOPPED), 1200.0, S, S + 1);
        CHECK(!s.signals(1250.0, true, S + 1).valid,
              "QA round 3: a packet of the old session does not become the new session's signal");
        // The new session's own 8480 is accepted, and replaces the old session's value.
        s.on_registers(entry(PRIMARY, ElevatorReg::STATUS, STOPPED), 1300.0, S + 1, S + 1);
        CHECK(s.signals(1350.0, true, S + 1).valid && !s.signals(1350.0, true, S + 1).running,
              "the new session's 8480 is used");
        CHECK(!s.signals(1350.0, true, S).valid, "and the old session is gone");
        // A late packet of the old session must not overwrite the new session's value.
        s.on_registers(entry(PRIMARY, ElevatorReg::STATUS, RUN_BIT), 1400.0, S, S + 1);
        CHECK(s.signals(1450.0, true, S + 1).valid && !s.signals(1450.0, true, S + 1).running,
              "a late packet of the old session leaves the new session's signal alone");
    }
    std::printf("\n[test_cabin_signal] %d checks, %d failed\n", checks, failed);
    return failed ? 1 : 0;
}