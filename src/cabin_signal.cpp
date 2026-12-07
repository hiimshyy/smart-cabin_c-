#include "cabin_signal.h"

void CabinStatusSignal::on_registers(const std::vector<RegisterValueEntry>& values,
                                     double received_ms, std::uint64_t session,
                                     std::uint64_t current_session) {
    if (session != current_session) return; // a packet of an older session
    for (const RegisterValueEntry& entry : values) {
        if (entry.slave != slave_ || entry.reg != ElevatorReg::STATUS) continue;
        if (have_ && session == session_ && received_ms < status_ms_) continue; // keep the newer
        const StatusRegister8480 status = decode_status_8480(entry.value);
        running_    = status.running || status.up || status.down;
        status_ms_  = received_ms;
        have_       = true;
        session_    = session;
    }
}

void CabinStatusSignal::reset() {
    have_      = false;
    session_   = 0;
    running_   = false;
    status_ms_ = -1.0;
}

CabinSignals CabinStatusSignal::signals(double now_ms, bool link_up,
                                        std::uint64_t current_session) const {
    CabinSignals out;
    if (!link_up || !have_ || current_session == 0 || session_ != current_session) return out;
    // A value that arrived a moment after `now_ms` was taken (another thread) is fresh, not old.
    if (now_ms - status_ms_ > max_age_ms_) return out;
    out.valid   = true;
    out.running = running_;
    return out;
}