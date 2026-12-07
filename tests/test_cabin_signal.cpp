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
        CHECK(!s.signals(0.0, true).valid, "nothing received yet: no signal");
        s.on_registers(entry(PRIMARY, ElevatorReg::STATUS, RUN_BIT), 1000.0);
        CHECK(s.signals(1500.0, true).valid && s.signals(1500.0, true).running, "running bit");
        s.on_registers(entry(PRIMARY, ElevatorReg::STATUS, UP_BIT), 2000.0);
        CHECK(s.signals(2100.0, true).running, "up bit counts as running");
        s.on_registers(entry(PRIMARY, ElevatorReg::STATUS, DOWN_BIT), 3000.0);
        CHECK(s.signals(3100.0, true).running, "down bit counts as running");
        s.on_registers(entry(PRIMARY, ElevatorReg::STATUS, STOPPED), 4000.0);
        CHECK(s.signals(4100.0, true).valid && !s.signals(4100.0, true).running, "stopped");
    }
    // The QA case: a cached 8480 must age out even while other registers keep arriving.
    {
        CabinStatusSignal s(PRIMARY, 10000.0);
        s.on_registers(entry(PRIMARY, ElevatorReg::STATUS, STOPPED), 1000.0);
        for (double t = 2000.0; t <= 30000.0; t += 1000.0) {
            s.on_registers(entry(PRIMARY, ElevatorReg::FLOOR, 5), t);
            s.on_registers(entry(PRIMARY, ElevatorReg::DOOR_OUTPUT, 0), t);
        }
        CHECK(s.signals(10500.0, true).valid, "8480 is still fresh 9.5 s after it arrived");
        CHECK(!s.signals(30000.0, true).valid,
              "QA: 8480 is 29 s old; floor/door registers did not refresh it");
        CHECK(s.last_status_ms() == 1000.0, "the age is the age of the last 8480");
    }
    // Another cabin's 8480 is not ours.
    {
        CabinStatusSignal s(PRIMARY, 10000.0);
        s.on_registers(entry(PRIMARY + 1, ElevatorReg::STATUS, RUN_BIT), 1000.0);
        CHECK(!s.signals(1100.0, true).valid, "8480 of the other slave is ignored");
    }
    // Several entries in one message: only the primary 8480 is used.
    {
        CabinStatusSignal s(PRIMARY, 10000.0);
        std::vector<RegisterValueEntry> mixed = entry(PRIMARY, ElevatorReg::FLOOR, 7);
        const auto                      other = entry(PRIMARY + 1, ElevatorReg::STATUS, RUN_BIT);
        const auto                      mine  = entry(PRIMARY, ElevatorReg::STATUS, RUN_BIT);
        mixed.insert(mixed.end(), other.begin(), other.end());
        mixed.insert(mixed.end(), mine.begin(), mine.end());
        s.on_registers(mixed, 500.0);
        CHECK(s.signals(600.0, true).valid && s.signals(600.0, true).running, "picked the right entry");
    }
    // Link down / reset.
    {
        CabinStatusSignal s(PRIMARY, 10000.0);
        s.on_registers(entry(PRIMARY, ElevatorReg::STATUS, RUN_BIT), 1000.0);
        CHECK(!s.signals(1100.0, /*link_up=*/false).valid, "link down: no signal");
        s.reset();
        CHECK(!s.signals(1100.0, true).valid, "reset forgets the cached value");
    }
    // An older message that arrives late does not overwrite a newer value; a message stamped
    // a moment after `now` (another thread) counts as fresh, not as invalid.
    {
        CabinStatusSignal s(PRIMARY, 10000.0);
        s.on_registers(entry(PRIMARY, ElevatorReg::STATUS, STOPPED), 5000.0);
        s.on_registers(entry(PRIMARY, ElevatorReg::STATUS, RUN_BIT), 4000.0);
        CHECK(!s.signals(5100.0, true).running, "out-of-order older value ignored");
        CHECK(s.signals(4999.0, true).valid, "a value stamped slightly after now is fresh");
    }
    std::printf("\n[test_cabin_signal] %d checks, %d failed\n", checks, failed);
    return failed ? 1 : 0;
}