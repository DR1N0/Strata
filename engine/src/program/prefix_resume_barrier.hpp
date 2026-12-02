// Copyright (c) 2026 the Tectonic contributors (MIT).
#pragma once

#include "strata/core/boundary_wire.hpp"

#include <chrono>
#include <utility>

namespace strata::program {

// The stage-0 side of a resume attempt, independent of sockets and model state. The caller pins
// the route and uses an attempt ID that cannot be reused across worker lifetimes. Participants
// keep their restored state reserved until this attempt starts, is reset, or is abandoned.
class PrefixResumeBarrier {
public:
    using Clock = std::chrono::steady_clock;
    enum class Action { idle, wait, reset_path, start_suffix, start_cold, fail };

    PrefixResumeBarrier(core::BoundaryFrame proposal, int64_t tail_lo, int64_t tail_hi,
                        Clock::time_point deadline)
        : proposal_(std::move(proposal)), tail_lo_(tail_lo), tail_hi_(tail_hi), deadline_(deadline) {}

    // Only the final hop's return can authorize work. A miss does not authorize cold work: a
    // previous participant might already have restored state, or the failing restore might have
    // partially written its buffers. The caller must send a reset around the pinned path first.
    Action returned(const core::BoundaryFrame& frame, Clock::time_point now) {
        const Action current = tick(now);
        if (current != Action::wait) return current;
        if (frame.prefix_origin != proposal_.prefix_origin || frame.request_id != proposal_.request_id ||
            frame.session_id != proposal_.session_id ||
            frame.model_fingerprint != proposal_.model_fingerprint ||
            frame.layer_begin != tail_lo_ || frame.layer_end != tail_hi_ || frame.n_tensors != 0)
            return Action::wait;
        if (phase_ == Phase::resetting) {
            if (frame.kind != core::kBoundaryPrefixReset || frame.pos0 != 0 || frame.rows != 1 ||
                frame.next_token.size() != 1 || frame.next_token.front() != -1) return Action::wait;
            return finish(Action::start_cold);
        }
        if ((frame.kind != core::kBoundaryPrefixPrepare && frame.kind != core::kBoundaryPrefixMiss) ||
            frame.pos0 != proposal_.pos0 || frame.rows != proposal_.rows ||
            frame.next_token != proposal_.next_token) return Action::wait;
        if (frame.kind == core::kBoundaryPrefixPrepare) return finish(Action::start_suffix);
        phase_ = Phase::resetting;
        return Action::reset_path;
    }

    // The deadline covers the entire exchange, including a reset round trip. A timeout is not a
    // miss and cannot implicitly start a cold request on a path of unknown state.
    Action tick(Clock::time_point now) {
        if (phase_ == Phase::finished) return Action::idle;
        if (now >= deadline_ || proposal_.prefix_origin.empty() ||
            proposal_.kind != core::kBoundaryPrefixPrepare || proposal_.n_tensors != 0 ||
            proposal_.pos0 <= 0 || proposal_.rows != proposal_.pos0 || proposal_.rows > core::kBoundaryMaxFrameRows ||
            proposal_.next_token.size() != (size_t) proposal_.rows || tail_lo_ >= tail_hi_)
            return finish(Action::fail);
        return Action::wait;
    }

    Action abort() {
        return phase_ == Phase::finished ? Action::idle : finish(Action::fail);
    }

private:
    enum class Phase { preparing, resetting, finished };

    Action finish(Action action) {
        phase_ = Phase::finished;
        return action;
    }

    core::BoundaryFrame proposal_;
    int64_t tail_lo_, tail_hi_;
    Clock::time_point deadline_;
    Phase phase_ = Phase::preparing;
};

} // namespace strata::program
