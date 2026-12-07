#pragma once

// Cabin motion signal for SOS-2: register 8480 of the primary elevator slave, nothing else.
//
// The age of the signal is the age of the last 8480 value, not of the last register message of
// any kind: other registers (floor 8465, door 8471/8472, call masks) arrive all the time and
// must not make an old "stopped" or "running" value look fresh (QA re-review P0).

#include "elevator_registers.h"
#include "fall_detector.h"

#include <cstdint>
#include <vector>

class CabinStatusSignal {
public:
    CabinStatusSignal(int primary_slave, double max_age_ms)
        : slave_(primary_slave), max_age_ms_(max_age_ms) {}

    // Feeds one CONN_DATA update. Only the primary slave's 8480 entry is used; every other
    // entry is ignored. `received_ms` is the steady-clock time the message arrived.
    void on_registers(const std::vector<RegisterValueEntry>& values, double received_ms);

    // The link dropped: the cached value says nothing about the cabin any more.
    void reset();

    // valid = link up AND an 8480 value that is at most max_age_ms old.
    CabinSignals signals(double now_ms, bool link_up) const;

    double last_status_ms() const {
        return status_ms_;
    }

private:
    int           slave_;
    double        max_age_ms_;
    bool          have_     = false;
    bool          running_  = false;
    double        status_ms_ = -1.0;
};