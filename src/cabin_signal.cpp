#include "cabin_signal.h"

void CabinStatusSignal::on_registers(const std::vector<RegisterValueEntry>& values,
                                     double received_ms) {
    for (const RegisterValueEntry& entry : values) {
        if (entry.slave != slave_ || entry.reg != ElevatorReg::STATUS) continue;
        if (have_ && received_ms < status_ms_) continue; // out of order: keep the newer value
        const StatusRegister8480 status = decode_status_8480(entry.value);
        running_    = status.running || status.up || status.down;
        status_ms_  = received_ms;
        have_       = true;
    }
}

void CabinStatusSignal::reset() {
    have_      = false;
    running_   = false;
    status_ms_ = -1.0;
}

CabinSignals CabinStatusSignal::signals(double now_ms, bool link_up) const {
    CabinSignals out;
    if (!link_up || !have_) return out;
    // A value that arrived a moment after `now_ms` was taken (another thread) is fresh, not old.
    if (now_ms - status_ms_ > max_age_ms_) return out;
    out.valid   = true;
    out.running = running_;
    return out;
}