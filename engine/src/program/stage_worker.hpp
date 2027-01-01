// A stage's engine, told nothing about the network.
//
// The engine links to the daemon (Tectonic: was "the local agent" - see StageWorkerConfig's field comments
// for why that word is retired) and does one thing: take a position in, put a position out. It does not
// listen on any port, does not know which node follows it, and does not decide when the request is over -
// max_new and EOS belong to the daemon, the only party that sees the whole route. Keeping topology out of
// the compute unit is what lets a route change (A->C becoming A->D) without restarting an engine.
#pragma once
#include "strata/core/boundary_socket.hpp"
#include "strata/core/boundary_wire.hpp"
#include "strata/core/control_wire.hpp"
#include "strata/core/entry_bridge.hpp"
#include "prefix_resume_barrier.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#if defined(__APPLE__)
#include <unistd.h>   // getppid, for the parent watch
#endif
#include <vector>

namespace strata::program {
// True if a sampled token ends generation on its own - model knowledge this file otherwise has none
// of (see the header comment above). See StageWorkerConfig::is_eos.
using StageWorkerIsEOS = std::function<bool(int32_t token)>;

struct StageWorkerConfig {
    int worker_data_port = 0;           // Tectonic: was `agent`; the daemon's data port, dialled on loopback
    // Tectonic: the signal connection (cancel/shutdown) and the hello handshake on both connections are
    // wired up below, and (wire v4, ADR 0005; extended by the ADR 0005 addendum below) this loop's own
    // request bookkeeping is keyed by BoundaryFrame::request_id, with `batch` independently resident slots
    // (R/GDN/QSA-cache/PLE-history each): more than one request can be ACTUALLY COMPUTING, interleaved -
    // one decode step at a time per slot, cycling - not just dispatched without corrupting each other.
    // This is still not `Verifier::run_slot_rows`' kernel-level BATCHING (Tier 2: several slots' decode
    // steps combined into one kernel call, S > 1): this loop always calls it (or the equivalent compute
    // callback) with exactly one active slot per invocation. See docs/FORK_LOG.md's 2026-11-19 section for
    // why that split is real in the underlying Verifier/BSlot implementation, not assumed.
    int worker_signal_port = 0;
    std::string instance_id;
    // --batch's value, self-reported in hello, AND the number of resident slots this loop actually
    // maintains (slot_state below is sized to it). A caller that wants true kernel-level batched
    // throughput (Tier 2) still needs separate work - this only interleaves single-slot compute steps,
    // which is a dispatch/scheduling change, not a GPU kernel-composition one.
    int batch = 1;
    int64_t lo = 0, hi = 0;     // this engine's layer range, and nothing else about its place in the mesh
    // Non-null only for the entry stage (lo == 0) of a single-stage (non-split) deployment - see
    // entry_bridge.hpp's header comment for exactly what this does and does not drive yet. Null (the
    // default) for every non-entry stage, and for an entry stage that has not been told to speak
    // gen/delta/done (today's real engine's current callers never set this).
    core::EntryBridge* entry_bridge = nullptr;
    // is_eos: true if a sampled token ends generation on its own, model knowledge this loop otherwise
    // has none of (see this struct's own "model-agnostic by design" framing above). Null (the default)
    // means no EOS checking - entry_bridge.hpp's ring-closing paths then stop only at max_new or
    // cancellation, same as before this existed. generate.cpp wires its own --eos-ids/--stop-eos
    // options into this without stage_worker.hpp ever learning what a token means.
    StageWorkerIsEOS is_eos;
    // Experimental downstream seam. A true result means an exact prefix was fully restored in
    // this slot; false may mean a partial restore and still requires reset. Real engines do not
    // configure it yet. The control response does not itself authorize computation.
    std::function<bool(int slot, const core::BoundaryFrame&, const std::atomic<bool>&)> prefix_restore;
    // Test-only head policy: provide one candidate position on a pinned two-stage path.
    std::function<int64_t(const core::GenFields&)> prefix_candidate;
    // Capture runs before the first verifier input, with all earlier prompt inputs committed.
    // The returned operation owns an unpublished snapshot; dropping it discards the snapshot.
    std::function<std::function<void()>(int slot, const core::BoundaryFrame&)> prefix_capture;
    int64_t prefix_tail_hi = 0;
    uint64_t prefix_model_fingerprint = 0;
    std::chrono::milliseconds prefix_lease{5000};
};
// Per-stage accounting for the whole session. The agent reads request k's own cost from the difference between
// rows k and k-1.
struct StageWorkerStats {
    int64_t positions = 0, prompt_positions = 0, requests = 0;
    double compute_ms = 0, net_send_ms = 0, net_recv_ms = 0;
    int64_t net_out_bytes = 0, net_in_bytes = 0;
    int64_t experts_streamed = 0, file_read_bytes = 0;
    // The prompt path's own numbers, kept apart from the decode counters: a prompt is where the wall clock went in
    // the 20K run, and without these the only evidence was a total that nobody could attribute.
    double prefill_ms = 0;
    int64_t prefill_tokens = 0, prefill_chunks = 0, prefill_experts = 0, prefill_resident = 0;
    double prefill_host_ms = 0;
};
// `slot` (ADR 0005 addendum): which of `batch` resident sessions this call reads and writes - the caller
// (generate.cpp) binds it to that slot's own SessionState (Verifier::init_slots / run_slot_rows with S=1,
// rows={slot}) before running. Two different `slot` values must never alias the same state; this loop's
// job is exactly to guarantee that, not the callback's. `input` is null exactly for a stage that owns the
// embedding (lo == 0): that stage starts from a token alone.
using StageWorkerCompute = std::function<bool(int slot, const core::BoundaryFrame* input, int32_t token,
                                              int64_t pos, core::BoundaryFrame& output, std::string& err)>;
// Called when a position 0 arrives for `slot`, which is how a new request starts there. session_zero covers
// R, the GDN recurrence, the QSA cache and the PLE history, for THAT slot's SessionState only; an engine
// that skipped this, or reset the wrong slot, would convolve one request's rows with another's.
using StageWorkerReset = std::function<bool(int slot, std::string&)>;
// Called from queue_gen (below) once it has resolved which slot a `gen` message's request will occupy,
// before any frame for that request is processed - the hook that lets a caller apply THIS request's own
// sampling (Verifier::set_slot_sampling), the same per-request mechanism --serve already uses, instead of
// the one, process-wide SamplerParams --tectonic used to be stuck with (docs/FORK_LOG.md, 2026-12-31).
// Optional: null for any caller that never routes `gen` messages (every section A-I test, a non-entry
// stage), so only --tectonic's entry-stage caller needs to pass one.
using StageWorkerSetSampling = std::function<bool(int slot, const core::GenFields&, std::string&)>;
// The prompt path, run against `slot`'s own SessionState/Prefill binding. Given the whole prompt it computes
// every position in chunked batches and hands each chunk over AS IT FINISHES, through `emit`. Emitting per
// chunk is not an optimisation: a 20K prompt's rows are about a gigabyte, so collecting them into one frame
// would exceed both the wire's payload bound and any sane receive buffer. This exists because a
// position-at-a-time prompt is not a design choice either - a real prompt would cost one chain round-trip
// per token, while chunks make it proportional to chunks. Prefill calls across different slots are never
// concurrent in this loop - see docs/FORK_LOG.md's 2026-11-19 section on why that is deliberate, not a gap.
using StageWorkerEmit = std::function<bool(core::BoundaryFrame&)>;
// `hand_rows` is null for the entry stage, which owns the embedding; every other stage is handed the prompt's whole
// row tensor, one row per token, in the same order.
/// `cancelled` is this slot's own cancel flag (it is the same atomic the signal thread sets). The engine
/// checks it between prompt chunks: without it a cancel that arrives during prefill is recorded and then
/// ignored until the whole prompt has been computed, so a request the caller abandoned still burns its
/// entire prefill on every stage (measured 2026-12-01: 13 x 26 MB frames pushed after the client was gone).
using StageWorkerPrefill = std::function<bool(int slot, const int32_t* tokens, int64_t n, int64_t pos0,
                                              const float* hand_rows, int64_t hand_elems,
                                              const std::atomic<bool>* cancelled,
                                              const StageWorkerEmit& emit, std::string& err)>;
inline bool stage_worker_run(const StageWorkerConfig& c, const StageWorkerCompute& compute,
                             const StageWorkerReset& reset, const StageWorkerPrefill& prefill,
                             StageWorkerStats* stats, std::string& err,
                             const StageWorkerSetSampling& set_sampling = nullptr) {
    using namespace core;
    const auto worker_start = std::chrono::steady_clock::now();
#if defined(__APPLE__)
    // No PR_SET_PDEATHSIG on macOS: if the daemon dies, this process is reparented to launchd and would
    // keep running forever. Linux gets the same guarantee from pdeathsig (Tectonic's childproc), Windows
    // from the job object. Five seconds is the same order as the daemon's own restart backoff.
    const pid_t parent_pid = ::getppid();
    std::thread([parent_pid]() {
        for (;;) {
            std::this_thread::sleep_for(std::chrono::seconds(5));
            if (::getppid() != parent_pid) {
                std::fprintf(stderr, "worker: the daemon that started this process is gone; exiting\n");
                std::fflush(stderr);
                std::_Exit(1);
            }
        }
    }).detach();
#endif
    BoundarySocket link;
    // The socket timeout is the idle window, not the request's duration: a stage that has nothing to do yet must
    // sit still until the entry stage's prompt arrives. 120 s was measured to be too short on a 4K prompt (the
    // head's prefill alone is ~45 s and the tail had already given up), and a longer prompt is worse. The default
    // is now 10 minutes; STRATA_STAGE_IDLE_TIMEOUT_MS overrides it for a caller that wants a tighter leash.
    // No socket idle timeout. A stage that has nothing to do yet must sit still until the entry
    // stage's prompt arrives - that is the normal state of a tail stage, not a fault, and a timeout
    // that fires on it kills a resident engine that docs/design/engine.md says must outlive a request.
    // The daemon now owns liveness (kPing/kPong on the signal connection, Tectonic 2026-12-01); a
    // connection whose peer is gone cannot happen silently, because the daemon is the peer and it is
    // also what kills this process when it exits (see the parent watch below).
    const int connect_ms = 10000;   // establishing the link still has a budget; waiting on it does not
    if (!link.connect_to("127.0.0.1", c.worker_data_port, connect_ms, err)) return false;
    std::fprintf(stderr, "worker: linked to the daemon's data port 127.0.0.1:%d, layers [%lld,%lld)\n",
                 c.worker_data_port, (long long) c.lo, (long long) c.hi);

    // Tectonic: the handshake, on both connections. Order between the two connections is not required
    // (docs/design/engine.md: "两条连接谁先连谁后连不强制顺序") - this implementation happens to connect
    // and shake hands on the data connection first, purely because it is the one already open above.
    core::HelloFields hello;
    hello.instance_id = c.instance_id;
    hello.layer_begin = c.lo;
    hello.layer_end = c.hi;
    hello.batch = c.batch;
    hello.cap_cancel = true;    // the signal connection below is what makes this true, not a promise
    hello.build_name = "strata";
    if (!core::control_send_hello(link, hello, err)) return false;
    if (!core::control_recv_hello_reply(link, err)) return false;

    core::BoundarySocket signal_link;
    bool have_signal = false;
    if (c.worker_signal_port > 0) {
        if (!signal_link.connect_to("127.0.0.1", c.worker_signal_port, connect_ms, err)) return false;
        if (!core::control_send_hello(signal_link, hello, err)) return false;
        if (!core::control_recv_hello_reply(signal_link, err)) return false;
        have_signal = true;
        std::fprintf(stderr, "worker: linked to the daemon's signal port 127.0.0.1:%d\n",
                     c.worker_signal_port);
    }
    if (!core::control_send_ready(link, err)) return false;

    // Tectonic (ADR 0005 addendum, "Tier 1.5"): `batch` independently resident slots, replacing wire v4's
    // single implicit session. Each slot owns its own prefill accumulation buffers (touched only by this,
    // the main, thread - the signal thread never reaches into them) and its own cancellation flag (an
    // atomic, since the signal thread DOES write it). `state_mu` guards only the two maps' own structure
    // (insert/find/erase) and the `occupied`/assignment bookkeeping, not the buffers themselves. A
    // `SlotState&`/`*` obtained under the lock stays valid without holding it further: neither container
    // relocates an existing element's storage on an unrelated insert or erase, and this is the only thread
    // that ever erases from `request_slot` or flips `occupied` off.
    struct SnapshotAttempt {
        SnapshotAttempt(BoundaryFrame message, size_t count)
            : track(std::move(message)), committed(count), reused(count) {}
        BoundaryFrame track;
        size_t committed = 0;
        size_t reused = 0;
        bool input_matched = true;
        bool captured = false;
        bool sampled = false;
        std::function<void()> publish;
    };
    struct SlotState {
        bool occupied = false;
        bool prefix_reserved = false; // guarded by state_mu; never use current-slot cancel for this
        bool completion_claimed = false; // guarded by state_mu; a later cancel must not be accepted
        std::optional<SnapshotAttempt> snapshot;
        std::optional<BoundaryFrame> restored_prefix; // exact IDs and origin recorded at Start
        int64_t pf_n = -1, pf_elems = 0, pf_start = 0;
        int64_t prefix_next_pos = -1;
        uint64_t prefix_session = 0;
        std::vector<float> pf_rows;
        std::vector<int32_t> pf_tokens;
        std::atomic<bool> cancelled{false};
    };
    std::mutex state_mu;
    std::vector<SlotState> slot_state((size_t) std::max(1, c.batch));
    std::unordered_map<uint64_t, int> request_slot;   // request_id -> index into slot_state
    std::deque<std::pair<std::string, uint64_t>> ended_snapshots; // main thread only
    // Which request_id the main loop most recently started a position for. Call only while holding
    // state_mu. A `cancel` on the signal connection names a Tectonic-level STRING request_id
    // (SignalMessage::request_id) that this loop has no way to resolve to a wire request_id - only the
    // entry stage's gen/delta/done bridge keeps that mapping (entry_bridge.hpp), and teaching every
    // interior stage the same mapping is mesh orchestration work this round does not do (docs/FORK_LOG.md).
    // So a cancel here can only mean "whichever request I am computing right now" - true regardless of how
    // many slots are resident, since this is about which ONE position the signal race lands on.
    uint64_t current_request_id = 0;
    bool have_current = false;
    // Looks up request_id's slot, assigning a free one and resetting it ("nothing accumulated, not
    // cancelled") if this is the first time this request_id has been seen. -1 if new and no slot is free -
    // a protocol violation by whatever routed this request here (the entry bridge's own admission control,
    // or - for a non-entry stage - the mesh layer, neither of which this round allows to overrun `batch`
    // slots; see docs/FORK_LOG.md). Call only while holding state_mu. Field-by-field reset, not
    // `SlotState{}` assignment: the atomic `cancelled` member has no copy/move assignment to call.
    auto ensure_slot = [&](uint64_t rid) -> int {
        auto it = request_slot.find(rid);
        int idx;
        if (it != request_slot.end()) {
            idx = it->second;
            // Prefix tracking reserved this slot before position zero. Do not lose an accepted cancel.
            if (slot_state[(size_t) idx].snapshot) return idx;
        } else {
            idx = -1;
            for (size_t i = 0; i < slot_state.size(); ++i) {
                if (!slot_state[i].occupied) { idx = (int) i; break; }
            }
            if (idx < 0) return -1;
            slot_state[(size_t) idx].occupied = true;
            request_slot[rid] = idx;
        }
        SlotState& st = slot_state[(size_t) idx];
        st.prefix_reserved = false;
        st.completion_claimed = false;
        st.restored_prefix.reset();
        st.pf_n = -1;
        st.pf_elems = 0;
        st.pf_start = 0;
        st.prefix_next_pos = -1;
        st.prefix_session = 0;
        st.pf_rows.clear();
        st.pf_tokens.clear();
        st.cancelled.store(false, std::memory_order_relaxed);
        return idx;
    };
    // Looks up request_id's slot without touching its state - for a frame that continues a request already
    // in flight (not pos0 == 0, not kBoundaryRequest). -1 if not found: a position for a request this stage
    // never saw start, a protocol error. Call only while holding state_mu.
    auto find_slot = [&](uint64_t rid) -> int {
        auto it = request_slot.find(rid);
        return it == request_slot.end() ? -1 : it->second;
    };
    // Frees request_id's slot for reuse. A no-op if not found (a release racing another, or a request that
    // was never admitted). Call only while holding state_mu.
    auto release_slot = [&](uint64_t rid) {
        auto it = request_slot.find(rid);
        if (it == request_slot.end()) return;
        auto& st = slot_state[(size_t) it->second];
        if (st.snapshot) {
            ended_snapshots.emplace_back(std::move(st.snapshot->track.prefix_origin), rid);
            if (ended_snapshots.size() > 64) ended_snapshots.pop_front();
            st.snapshot.reset();
        }
        st.restored_prefix.reset();
        st.occupied = false;
        request_slot.erase(it);
    };

    // Tectonic (2026-11-29 two-machine cancel test): a cancelled request can still have a continuation
    // frame in flight - entry may have already sent position N+1 when the cancel landed - and release_slot
    // erases every trace of it, so the position branch below could not tell "cancelled a moment ago" from
    // "never admitted" and killed the stage (`a position continues a request this stage never started`).
    // Measured on real hardware: 3 of 4 cancel-while-idle cycles took that fatal, so every cancelled
    // request could cost an engine restart. The prompt-chunk branch already tolerated the same condition
    // (it drops the frame), so the tombstone only restores symmetry for the path that did not.
    //
    // Bounded on purpose: the reliable end-marker (entry's kBoundaryEnd) is usually NOT sent for a
    // cancelled request, so entries must also age out rather than wait for a frame that never comes.
    // Only this thread touches these (drains run on the main loop, the signal thread only sets flags).
    const size_t kCancelledTombstones = 64;
    std::deque<uint64_t> cancelled_order;
    std::unordered_set<uint64_t> cancelled_set;
    auto remember_cancelled = [&](uint64_t rid) {
        std::lock_guard<std::mutex> lock(state_mu);
        if (cancelled_set.insert(rid).second) {
            cancelled_order.push_back(rid);
            while (cancelled_order.size() > kCancelledTombstones) {
                cancelled_set.erase(cancelled_order.front());
                cancelled_order.pop_front();
            }
        }
    };
    auto forget_cancelled = [&](uint64_t rid) {
        std::lock_guard<std::mutex> lock(state_mu);
        if (cancelled_set.erase(rid) > 0) {
            for (auto it = cancelled_order.begin(); it != cancelled_order.end(); ++it) {
                if (*it == rid) { cancelled_order.erase(it); break; }
            }
        }
    };
    auto was_cancelled_before = [&](uint64_t rid) {
        std::lock_guard<std::mutex> lock(state_mu);
        return cancelled_set.find(rid) != cancelled_set.end();
    };

    // Tectonic: shutdown still ends the whole process regardless of how many requests are in flight -
    // there is no per-request "stop accepting new work but drain the rest" in this round.
    std::atomic<bool> shutdown_requested{false};
    std::thread signal_thread;
    if (have_signal) {
        signal_thread = std::thread([&signal_link, &shutdown_requested, &link, &state_mu, &request_slot,
                                     &slot_state, &current_request_id, &have_current, &c, &worker_start]() {
            for (;;) {
                core::SignalMessage msg;
                std::string serr;
                if (!core::control_recv_signal(signal_link, msg, serr)) {
                    // The signal connection closing or erroring ends this thread quietly: the main loop's
                    // own data-connection failure (if any) is what stage_worker_run reports, not this one.
                    return;
                }
                if (msg.kind == core::SignalMessage::Kind::kPing) {
                    // The daemon's liveness probe. Answering it is the whole point: "the process exists"
                    // and "the stage loop is turning" are different facts, and only the second one says
                    // this worker can serve. The status travels back in the same frame so a probe and a
                    // status read are one round trip (2026-12-01).
                    core::PongStatus st;
                    st.batch = c.batch;
                    st.uptime_ms = (int64_t) std::chrono::duration_cast<std::chrono::milliseconds>(
                                        std::chrono::steady_clock::now() - worker_start).count();
                    {
                        std::lock_guard<std::mutex> lock(state_mu);
                        st.slots_in_flight = (int) request_slot.size();
                    }
                    // The arena is not visible from here (it belongs to the compute backend), so these
                    // stay zero until a backend reports them: planned=0 means "not asked", not "empty".
                    std::string perr;
                    if (!core::control_send_pong(signal_link, st, perr)) return;
                    continue;
                }
                if (msg.kind == core::SignalMessage::Kind::kCancel) {
                    // Mark the slot of the request the cancel NAMES, not whichever one happens to be
                    // running. The earlier version used current_request_id here, on the reasoning
                    // (recorded on that field) that an interior stage has no way to turn the signal's
                    // Tectonic-level string id into this process's wire id. That reasoning is false on
                    // the ENTRY stage, which owns the bridge that holds exactly that mapping - and
                    // getting it wrong is not a missed cancel but a leaked one: the named request's
                    // slot is never marked, drain_cancelled_slots never closes it, its bridge entry is
                    // never released, and once entries_.size() reaches max_in_flight every later
                    // request is refused with batch_full (measured 2026-11-29 on a batch-of-1 entry
                    // stage: one abandoned request made the machine serve nothing, while the daemon's
                    // counters read empty because it had already given the slot up on its own side).
                    //
                    // Interior stages still have no reverse mapping, so they keep the old meaning -
                    // a cancel there is for the request this stage is computing, which is what
                    // current_request_id records. The entry case is the one that must be exact,
                    // because it is the one holding bridge entries against an admission limit.
                    uint64_t rid = 0;
                    bool have_rid = false;
                    if (c.entry_bridge != nullptr && !msg.request_id.empty()) {
                        have_rid = c.entry_bridge->resolve_reverse(msg.request_id, rid);
                    }
                    std::lock_guard<std::mutex> lock(state_mu);
                    if (!have_rid && have_current && !c.prefix_candidate) {
                        rid = current_request_id;
                        have_rid = true;
                    }
                    bool known = false;
                    if (have_rid) {
                        auto it = request_slot.find(rid);
                        if (it != request_slot.end()) {
                            auto& slot = slot_state[(size_t) it->second];
                            // A prepared tail has no mapping for the signal's string ID yet. An
                            // unrelated cancel must not clear it by guessing the current slot.
                            if (!slot.prefix_reserved && !slot.completion_claimed) {
                                slot.cancelled.store(true, std::memory_order_relaxed);
                                known = true;
                            }
                        }
                    }
                    // Tell the daemon whether this stage knew the request. Without it /cancel can only
                    // report "the message was written", and a cancel for an id this stage never started
                    // (a routing bug) looks identical to a completed stop (2026-12-01).
                    std::string aerr;
                    if (!core::control_send_cancel_ack(signal_link, msg.request_id, known ? "accepted" : "unknown", aerr))
                        return;
                } else if (msg.kind == core::SignalMessage::Kind::kShutdown) {
                    shutdown_requested.store(true, std::memory_order_relaxed);
                    link.close();   // unblocks the reader thread's blocking recv_frame
                    return;
                }
            }
        });
    }
    // Joins on every return path below, not just the bottom of the function: a std::thread that is still
    // joinable at destruction calls std::terminate, and this function returns from inside the loop on
    // most error paths.
    struct SignalJoinGuard {
        std::thread* t;
        ~SignalJoinGuard() { if (t && t->joinable()) t->join(); }
    } signal_join_guard{&signal_thread};

    const bool debug_wire = std::getenv("STRATA_DEBUG_STAGE_WIRE") != nullptr;
    using TraceClock = std::chrono::steady_clock;
    auto trace_frame = [&](const char* event, const BoundaryFrame& f, const char* detail = "-",
                           double elapsed_ms = 0, TraceClock::time_point deadline = TraceClock::time_point::max()) {
        if (!debug_wire) return;
        const auto remaining_ms = deadline == TraceClock::time_point::max() ? int64_t(-1) :
            (int64_t) std::chrono::duration_cast<std::chrono::milliseconds>(deadline - TraceClock::now()).count();
        std::fprintf(stderr, "[wire-debug lo=%lld hi=%lld] %s instance=%.256s origin=%.256s "
                     "request_id=%llu session_id=%llu kind=%u pos0=%lld rows=%lld producer=[%lld,%lld) "
                     "detail=%s elapsed_ms=%.3f remaining_ms=%lld\n",
                     (long long)c.lo, (long long)c.hi, event, c.instance_id.c_str(), f.prefix_origin.c_str(),
                     (unsigned long long)f.request_id, (unsigned long long)f.session_id, (unsigned)f.kind,
                     (long long)f.pos0, (long long)f.rows, (long long)f.layer_begin, (long long)f.layer_end,
                     detail, elapsed_ms, (long long)remaining_ms);
        std::fflush(stderr);
    };
    auto send = [&](const BoundaryFrame& f) {
        std::vector<uint8_t> bytes;
        if (!boundary_serialize(f, bytes, err)) {
            trace_frame("SEND_REJECTED", f, "serialize_failed");
            return false;
        }
        trace_frame("SEND_BEGIN", f);
        const auto t0 = std::chrono::steady_clock::now();
        const bool sent = link.send_frame(bytes, err);
        trace_frame("SEND_END", f, sent ? "socket_write_ok" : "socket_write_failed",
                    std::chrono::duration<double, std::milli>(TraceClock::now() - t0).count());
        if (!sent) return false;
        if (stats) {
            stats->net_send_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            stats->net_out_bytes += (int64_t) bytes.size();
        }
        return true;
    };

    auto finish_snapshot = [&](uint64_t rid, bool success) -> bool {
        int slot;
        {
            std::lock_guard<std::mutex> lock(state_mu);
            slot = find_slot(rid);
        }
        if (slot < 0 || !slot_state[(size_t) slot].snapshot) return true;
        auto attempt = std::move(*slot_state[(size_t) slot].snapshot);
        slot_state[(size_t) slot].snapshot.reset();
        if (success) {
            if (attempt.publish && attempt.sampled) {
                attempt.track.kind = kBoundaryPrefixPublish;
                if (!send(attempt.track)) return false;
                attempt.publish();
            }
        } else {
            attempt.track.kind = kBoundaryPrefixAbort;
            if (!send(attempt.track)) return false;
        }
        return true;
    };
    auto abort_failed_head = [&](uint64_t rid) {
        if (!c.entry_bridge) return;
        auto reason = std::move(err);
        (void) finish_snapshot(rid, false);   // best effort if transport itself failed
        err = std::move(reason);
    };
    // Only successful prompt operations advance the captured token boundary. Earlier warm IDs
    // count only after Start, and the final prompt token is always the first verifier input.
    auto note_prefill = [&](SlotState& st, int64_t pos, const int32_t* tokens, int64_t count) {
        if (!st.snapshot || !st.snapshot->input_matched) return;
        auto& attempt = *st.snapshot;
        const auto& expected = attempt.track.next_token;
        if (pos < 0 || (uint64_t) pos != attempt.committed || attempt.committed > expected.size() ||
            count <= 0 || (uint64_t) count > expected.size() - attempt.committed ||
            !std::equal(tokens, tokens + count, expected.begin() + attempt.committed)) {
            attempt.input_matched = false;
            return;
        }
        attempt.committed += (size_t) count;
    };

    // Tectonic (real cross-machine evidence, 2026-11-21): the per-position was_cancelled check below
    // only ever runs when a frame for THAT SAME request_id arrives - fine for a cancel racing a still-
    // flowing decode, but an explicit cancel (as opposed to a disconnect this loop's upstream notices on
    // its own) makes the upstream stop sending entirely, so that frame never comes and the slot stays
    // held forever (observed: a cancelled request's tail-side slot wedged until a full worker restart,
    // confirmed via real cross-machine mesh debug logging - see docs/FORK_LOG.md). Called from the main
    // loop's own idle-wait timeout (not the signal thread - sending stays on this one thread, same as
    // every other `send`/`control_send_*` call here), it sweeps for slots the signal thread marked
    // cancelled that a frame will never arrive to close out, and closes them exactly like the
    // was_cancelled branch does.
    auto drain_cancelled_slots = [&]() -> bool {
        std::vector<uint64_t> to_close;
        {
            std::lock_guard<std::mutex> lock(state_mu);
            for (auto& kv : request_slot) {
                if (slot_state[(size_t) kv.second].cancelled.exchange(false, std::memory_order_relaxed)) {
                    to_close.push_back(kv.first);
                }
            }
        }
        for (uint64_t rid : to_close) {
            std::string tectonic_id;
            if (c.entry_bridge != nullptr && c.entry_bridge->resolve(rid, tectonic_id)) {
                if (!finish_snapshot(rid, false)) return false;
                if (!control_send_error(link, tectonic_id, "cancelled", "request cancelled", err)) return false;
                c.entry_bridge->release(rid);
                std::fprintf(stderr, "worker: cancelled request %llu (%s) while idle (no further frame was coming)\n",
                             (unsigned long long) rid, tectonic_id.c_str());
            } else {
                BoundaryFrame cancel_end;
                cancel_end.kind = kBoundaryEnd;
                cancel_end.request_id = rid;
                cancel_end.rows = 1;
                cancel_end.pos0 = 0;
                cancel_end.layer_begin = c.lo;
                cancel_end.layer_end = c.hi;
                if (!send(cancel_end)) return false;
                std::fprintf(stderr, "worker: cancelled request %llu while idle (no further frame was coming)\n",
                             (unsigned long long) rid);
            }
            remember_cancelled(rid);
            std::lock_guard<std::mutex> lock(state_mu);
            release_slot(rid);
        }
        return true;
    };

    // Tectonic (ADR 0005 addendum): `link` is now read by its OWN thread, decoupled from the main loop's
    // compute/dispatch. Without this, admitting a new request while another is already resident would be
    // impossible: the old design only ever read the socket when it had nothing else to do, so a slot's own
    // decode-continuation frames (self-fed or arriving from a neighbour) always starved out a waiting `gen`
    // until that slot's request fully finished (see docs/FORK_LOG.md's 2026-11-19 section for how this was
    // found - the same way the Tier 1 round found the current_request_id bug, by writing the test first).
    // `BoundarySocket::send`/`recv` touch no shared mutable state beyond the OS file descriptor itself (the
    // same reasoning the signal connection's own independent thread already relies on), so a reader thread
    // here and `send` above on the main thread are safe together.
    std::mutex incoming_mu;
    std::condition_variable incoming_cv;
    std::deque<std::vector<uint8_t>> incoming;
    bool reader_done = false;
    std::string reader_err;
    std::thread reader_thread([&] {
        for (;;) {
            std::vector<uint8_t> bytes;
            const auto t0 = std::chrono::steady_clock::now();
            if (!link.recv_frame(bytes, reader_err, size_t(256) << 20)) {
                if (debug_wire) {
                    std::fprintf(stderr, "[wire-debug lo=%lld hi=%lld] RECV FAILED: %s\n",
                                 (long long) c.lo, (long long) c.hi, reader_err.c_str());
                    std::fflush(stderr);
                }
                std::lock_guard<std::mutex> lock(incoming_mu);
                reader_done = true;
                incoming_cv.notify_all();
                return;
            }
            if (debug_wire) {
                std::fprintf(stderr, "[wire-debug lo=%lld hi=%lld] RECV bytes=%zu\n",
                             (long long) c.lo, (long long) c.hi, bytes.size());
                std::fflush(stderr);
            }
            if (stats) {
                stats->net_recv_ms +=
                    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
                stats->net_in_bytes += (int64_t) bytes.size();
            }
            {
                std::lock_guard<std::mutex> lock(incoming_mu);
                incoming.push_back(std::move(bytes));
            }
            incoming_cv.notify_one();
        }
    });
    struct ReaderJoinGuard {
        std::thread* t;
        ~ReaderJoinGuard() { if (t && t->joinable()) t->join(); }
    } reader_join_guard{&reader_thread};
    // Declared last so it destructs first: closes both sockets before the join guards above run theirs.
    // Without this, any return other than the signal thread's own kShutdown handling leaves the reader
    // (and signal thread) blocked in recv_frame forever, and the joins above never complete.
    struct CloseLinksGuard {
        BoundarySocket* link;
        BoundarySocket* signal_link;
        ~CloseLinksGuard() {
            if (link) link->close();
            if (signal_link) signal_link->close();
        }
    } close_links_guard{&link, have_signal ? &signal_link : nullptr};

    // A stage with an upstream cannot act on one chunk frame: its prompt path needs EVERY row before it runs,
    // because those rows are one tensor in token order. So the upstream stage first sends the prompt itself (a
    // header frame carrying all its tokens), then the chunk frames; this side accumulates until it has them all.
    // An entry stage does the opposite: it receives the prompt and EMITS chunk frames as its prompt path runs.
    // (Tectonic, wire v4: this accumulation state lives per-slot in `slot_state`, not in variables shared by
    // every request on the connection.)
    //
    // Tectonic (entry bridge + ADR 0005 addendum, "Tier 1.5"): frames this loop synthesizes for itself - the
    // entry bridge's `gen` turns into one or two kBoundaryPrompt/kBoundaryRows-shaped `in`s, and a sampled
    // token not yet at max_new turns into the next position's `in` (see the per-position branch's tail) -
    // are queued in `pending` and consumed before falling back to the socket's own queue (`incoming`,
    // filled by the reader thread above). Checking `incoming` FIRST, every iteration, rather than draining
    // `pending` to empty first, is what makes admitting a new request possible while another slot is mid
    // self-feed: the old (Tier 1) order starved new admissions behind an already-resident slot's decode
    // loop for as long as that slot stayed busy - found by writing this round's test, not predicted
    // (docs/FORK_LOG.md's 2026-11-19 section).
    // A frame this stage cannot use is the UPSTREAM's problem: drop it and keep serving. Killing the
    // process over a malformed frame takes every other request in flight with it, and a stage has no way
    // to resynchronise a peer by dying - the peer just reconnects and sends again. The one thing that is
    // still fatal is a transport failure (send/recv returning an error), which means the peer is gone.
    auto drop_frame = [&](const char* why) {
        std::fprintf(stderr, "worker: dropped an unusable frame from the upstream: %s (lo=%lld hi=%lld)\n", why,
                     (long long) c.lo, (long long) c.hi);
        std::fflush(stderr);
    };

    // A prepared prefix owns the serial downstream slot until reset or expiry. Keep this
    // separate from ordinary prompt assembly: neither a proposal nor its echo is a work frame.
    const bool prefix_receiver = c.lo > 0 && c.batch == 1 && c.prefix_restore && reset;
    struct PreparedPrefix {
        BoundaryFrame proposal;
        int slot;
        std::chrono::steady_clock::time_point expires;
        bool restored = false;
    };
    std::optional<PreparedPrefix> prepared;
    struct PrefixAttempt {
        std::string origin;
        uint64_t request;
    };
    std::deque<PrefixAttempt> retired_prefixes;
    auto retire_prefix = [&] {
        retired_prefixes.push_back({std::move(prepared->proposal.prefix_origin), prepared->proposal.request_id});
        if (retired_prefixes.size() > kCancelledTombstones) retired_prefixes.pop_front();
    };
    auto reset_prefix = [&]() -> bool {
        trace_frame("TAIL_RESET_BEGIN", prepared->proposal, "reset_backend", 0, prepared->expires);
        const auto t0 = TraceClock::now();
        const bool cleared = reset(prepared->slot, err);
        trace_frame("TAIL_RESET_END", prepared->proposal, cleared ? "reset_ok" : "reset_failed",
                    std::chrono::duration<double, std::milli>(TraceClock::now() - t0).count(), prepared->expires);
        if (!cleared) return false;
        const auto rid = prepared->proposal.request_id;
        retire_prefix();
        {
            std::lock_guard<std::mutex> lock(state_mu);
            release_slot(rid);
            if (have_current && current_request_id == rid) have_current = false;
        }
        prepared.reset();
        return true;
    };
    const bool prefix_head = c.lo == 0 && c.batch == 1 && c.entry_bridge && c.prefix_candidate &&
                             c.prefix_restore && c.prefix_tail_hi > c.hi && !c.instance_id.empty() && reset && prefill;
    std::vector<BoundaryFrame> pending;
    auto queue_gen = [&](const GenFields& gf, uint64_t rid, int64_t resume_at) -> bool {
        // Prefill the prefix/suffix up to (but never including) the final input token. The
        // verifier consumes that token as its first sample-bearing position, cold or warm.
        const int64_t last = (int64_t) gf.tokens.size() - 1;
        // Apply this request's own sampling before any frame for it is processed - resolving (not
        // reserving twice: find_slot first, same as the prefix-capture block below) whichever slot it
        // will occupy. Additive: a null set_sampling (every section A-I test, any caller that is not
        // --tectonic's entry stage) skips this entirely, so nothing about an existing deployment changes.
        if (set_sampling) {
            int slot;
            {
                std::lock_guard<std::mutex> lock(state_mu);
                slot = find_slot(rid);
                if (slot < 0) slot = ensure_slot(rid);
            }
            if (slot < 0) { err = "worker: no slot for request sampling"; return false; }
            if (!set_sampling(slot, gf, err)) return false;
        }
        if (prefix_head && c.prefix_capture && !gf.frontend_instance_id.empty() && last > 0 &&
            last <= kBoundaryMaxFrameRows) {
            BoundaryFrame track;
            track.kind = kBoundaryPrefixTrack;
            track.request_id = rid;
            track.session_id = gf.session_id;
            track.prefix_origin = c.instance_id;
            track.model_fingerprint = c.prefix_model_fingerprint;
            track.layer_begin = c.lo;
            track.layer_end = c.hi;
            track.pos0 = track.rows = last;
            track.next_token.assign(gf.tokens.begin(), gf.tokens.end() - 1);
            {
                std::lock_guard<std::mutex> lock(state_mu);
                int slot = find_slot(rid);
                if (slot < 0) slot = ensure_slot(rid);
                if (slot < 0) { err = "worker: no slot for prefix capture"; return false; }
                slot_state[(size_t) slot].snapshot.emplace(SnapshotAttempt{track, (size_t) resume_at});
                current_request_id = rid;
                have_current = true;
            }
            if (!send(track)) return false;
        }
        if (resume_at < last) {
            BoundaryFrame prompt;
            prompt.kind = kBoundaryPrompt;
            prompt.request_id = rid;
            prompt.session_id = gf.session_id;
            prompt.pos0 = resume_at;
            prompt.rows = last - resume_at;
            prompt.next_token.assign(gf.tokens.begin() + resume_at, gf.tokens.end() - 1);
            pending.push_back(std::move(prompt));
        }
        BoundaryFrame first;
        first.kind = kBoundaryRows;
        first.request_id = rid;
        first.session_id = gf.session_id;
        first.pos0 = last;
        first.rows = 1;
        first.next_token.assign(1, gf.tokens.back());
        pending.push_back(std::move(first));
        return true;
    };
    using PrefixClock = PrefixResumeBarrier::Clock;
    using PrefixAction = PrefixResumeBarrier::Action;
    struct HeadPrefix {
        GenFields gen;
        BoundaryFrame proposal;
        int slot;
        PrefixResumeBarrier barrier;
        bool reset_sent = false;
        bool cancelled = false;
        PrefixClock::time_point deadline;
    };
    std::optional<HeadPrefix> head;
    auto prepare_reset = [&]() -> bool {
        if (head->reset_sent) return true;
        trace_frame("HEAD_RESET_BEGIN", head->proposal, "reset_backend", 0, head->deadline);
        const auto t0 = TraceClock::now();
        const bool cleared = reset(head->slot, err);
        trace_frame("HEAD_RESET_END", head->proposal, cleared ? "reset_ok" : "reset_failed",
                    std::chrono::duration<double, std::milli>(TraceClock::now() - t0).count(), head->deadline);
        if (!cleared) return false;
        BoundaryFrame message = head->proposal;
        message.kind = kBoundaryPrefixReset;
        message.pos0 = 0;
        message.rows = 1;
        message.next_token = {-1};
        head->reset_sent = true;
        return send(message);
    };
    auto fail_prefix_head = [&](const char* code, const char* text) -> bool {
        const auto rid = head->proposal.request_id;
        if (!control_send_error(link, head->gen.request_id, code, text, err)) return false;
        c.entry_bridge->release(rid);
        remember_cancelled(rid);
        {
            std::lock_guard<std::mutex> state_lock(state_mu);
            release_slot(rid);
        }
        head.reset();
        return true;
    };
    auto poll_prefix_head = [&]() -> bool {
        if (!head) return true;
        const char* phase = head->barrier.phase_name();
        if (head->barrier.tick(PrefixClock::now()) == PrefixAction::fail) {
            trace_frame("HEAD_TIMEOUT", head->proposal, phase, 0, head->deadline);
            const std::string reason = std::string("prefix preparation or reset did not complete (phase=") +
                                       phase + ", reason=" + head->barrier.last_decision() + ")";
            if (!fail_prefix_head("prefix_unavailable", reason.c_str())) return false;
            // Do not admit another request on a path that has not confirmed cleanup.
            err = "worker: timed out waiting for prefix cleanup";
            return false;
        }
        if (!head->cancelled && slot_state[(size_t) head->slot].cancelled.load(std::memory_order_relaxed)) {
            head->cancelled = true;
            if (!prepare_reset()) return false;
        }
        return true;
    };
    auto handle_prefix_control = [&](BoundaryFrame& frame) -> bool {
        if (boundary_is_prefix_lifecycle(frame.kind)) {
            if (!prefix_receiver || !c.prefix_capture || prepared || frame.layer_begin != 0 ||
                frame.layer_end != c.lo || frame.model_fingerprint != c.prefix_model_fingerprint) return true;
            if (frame.kind == kBoundaryPrefixTrack &&
                std::find(ended_snapshots.begin(), ended_snapshots.end(),
                          std::pair{frame.prefix_origin, frame.request_id}) != ended_snapshots.end()) return true;
            int slot;
            bool new_reservation = false;
            {
                std::lock_guard<std::mutex> lock(state_mu);
                slot = find_slot(frame.request_id);
                if (slot < 0 && frame.kind == kBoundaryPrefixTrack && request_slot.empty()) {
                    slot = ensure_slot(frame.request_id);
                    new_reservation = slot >= 0;
                }
            }
            if (slot < 0) return true;
            auto& st = slot_state[(size_t) slot];
            if (frame.kind == kBoundaryPrefixTrack) {
                if (st.snapshot || (!new_reservation && !st.restored_prefix)) return true;
                size_t restored = 0;
                if (st.prefix_next_pos >= 0) {
                    if (!st.restored_prefix) return true;
                    const auto& prefix = *st.restored_prefix;
                    if (frame.session_id != prefix.session_id || frame.prefix_origin != prefix.prefix_origin ||
                        frame.model_fingerprint != prefix.model_fingerprint ||
                        frame.next_token.size() < prefix.next_token.size() ||
                        !std::equal(prefix.next_token.begin(), prefix.next_token.end(), frame.next_token.begin())) return true;
                    restored = prefix.next_token.size();
                }
                st.snapshot.emplace(SnapshotAttempt{std::move(frame), restored});
                // The head will send a fully tagged abort; don't guess this request from a
                // legacy signal containing only the Tectonic-level string ID.
                std::lock_guard<std::mutex> lock(state_mu);
                st.prefix_reserved = true;
                return true;
            }
            if (!st.snapshot) return true;
            auto& attempt = *st.snapshot;
            const auto& track = attempt.track;
            if (frame.prefix_origin != track.prefix_origin || frame.session_id != track.session_id ||
                frame.pos0 != track.pos0 || frame.next_token != track.next_token) return true;
            if (frame.kind == kBoundaryPrefixPublish) {
                if (attempt.sampled && attempt.publish) {
                    auto publish = std::move(attempt.publish);
                    publish();
                }
            } else {
                const auto rid = frame.request_id;
                remember_cancelled(rid);
                std::lock_guard<std::mutex> lock(state_mu);
                release_slot(rid);
                if (have_current && current_request_id == rid) have_current = false;
            }
            return true;
        }
        if (prefix_head) {
            if (!head) { trace_frame("HEAD_IGNORED", frame, "no_pending_attempt"); return true; }
            if (!poll_prefix_head()) return false;
            const auto& original = head->proposal;
            if (head->cancelled) {
                if (frame.kind == kBoundaryPrefixReset && frame.layer_begin == c.hi && frame.layer_end == c.prefix_tail_hi &&
                    frame.request_id == original.request_id && frame.session_id == original.session_id &&
                    frame.model_fingerprint == original.model_fingerprint && frame.prefix_origin == original.prefix_origin)
                    return fail_prefix_head("cancelled", "request cancelled");
                return true;
            }
            const auto phase = head->barrier.phase_name();
            const auto action = head->barrier.returned(frame, PrefixClock::now());
            trace_frame("HEAD_RESPONSE", frame, head->barrier.last_decision(), 0, head->deadline);
            switch (action) {
            case PrefixAction::reset_path:
                return prepare_reset();
            case PrefixAction::start_cold:
                if (!queue_gen(head->gen, original.request_id, 0)) return false;
                head.reset();
                return true;
            case PrefixAction::start_suffix: {
                BoundaryFrame start = original;
                start.kind = kBoundaryPrefixStart;
                if (!send(start)) return false;
                // This flag selects solo prefill even if only one suffix row remains.
                auto& slot = slot_state[(size_t) head->slot];
                slot.prefix_next_pos = original.pos0;
                slot.prefix_session = original.session_id;
                if (!queue_gen(head->gen, original.request_id, original.pos0)) return false;
                head.reset();
                return true;
            }
            case PrefixAction::fail: {
                const std::string reason = std::string("prefix confirmation failed (phase=") + phase +
                                           ", reason=" + head->barrier.last_decision() + ")";
                if (!fail_prefix_head("prefix_unavailable", reason.c_str())) return false;
                err = "worker: timed out waiting for prefix confirmation";
                return false;
            }
            default:
                return true;
            }
        }
        if (!prefix_receiver || frame.layer_begin != 0 || frame.layer_end != c.lo) {
            trace_frame("TAIL_IGNORED", frame, "unsupported_or_producer_mismatch");
            drop_frame("unexpected prefix control frame");
            return true;
        }
        if (frame.kind == kBoundaryPrefixReset || frame.kind == kBoundaryPrefixStart) {
            if (!prepared) { trace_frame("TAIL_IGNORED", frame, "no_prepared_attempt"); return true; }
            const auto& proposal = prepared->proposal;
            if (frame.prefix_origin != proposal.prefix_origin || frame.request_id != proposal.request_id ||
                frame.session_id != proposal.session_id || frame.model_fingerprint != proposal.model_fingerprint) {
                trace_frame("TAIL_IGNORED", frame, "attempt_identity_mismatch", 0, prepared->expires);
                return true;
            }
            if (frame.kind == kBoundaryPrefixStart) {
                if (!prepared->restored || frame.pos0 != proposal.pos0 || frame.next_token != proposal.next_token ||
                    std::chrono::steady_clock::now() >= prepared->expires) {
                    trace_frame("TAIL_IGNORED", frame, "start_not_restored_or_expired", 0, prepared->expires);
                    return true;
                }
                auto& slot = slot_state[(size_t) prepared->slot];
                slot.prefix_next_pos = proposal.pos0;
                slot.prefix_session = proposal.session_id;
                if (c.prefix_capture) slot.restored_prefix = proposal;
                // The calculation slot is now owned by the original request, not the lease.
                // Preserve the reservation flag until release: exact named cancel is not wired for this path.
                trace_frame("TAIL_START", frame, "accepted", 0, prepared->expires);
                retire_prefix();
                prepared.reset();
                return true;
            }
            // Echo reset only after the backend has successfully cleared any partial restore.
            if (!reset_prefix()) return false;
        } else {
            if (frame.kind != kBoundaryPrefixPrepare || prepared ||
                std::any_of(retired_prefixes.begin(), retired_prefixes.end(), [&](const PrefixAttempt& attempt) {
                    return attempt.origin == frame.prefix_origin && attempt.request == frame.request_id;
                })) {
                trace_frame("TAIL_IGNORED", frame, prepared ? "attempt_already_prepared" : "unsupported_or_retired_attempt");
                return true;
            }
            int slot = -1;
            {
                std::lock_guard<std::mutex> lock(state_mu);
                if (request_slot.empty()) {
                    slot = ensure_slot(frame.request_id);
                    if (slot >= 0) {
                        slot_state[(size_t) slot].prefix_reserved = true;
                        current_request_id = frame.request_id;
                        have_current = true;
                    }
                }
            }
            if (slot < 0) {
                trace_frame("TAIL_IGNORED", frame, "stage_not_idle");
                drop_frame("prefix proposal requires an idle stage");
                return true;
            }
            const auto expires = std::chrono::steady_clock::now() + c.prefix_lease;
            prepared.emplace(PreparedPrefix{frame, slot, expires});
            const auto& cancelled = slot_state[(size_t) slot].cancelled;
            trace_frame("TAIL_RESTORE_BEGIN", frame, "restore_backend", 0, expires);
            const auto t0 = TraceClock::now();
            const bool restored = c.prefix_restore(slot, frame, cancelled);
            trace_frame("TAIL_RESTORE_END", frame, restored ? "restored" : "miss_or_restore_failed",
                        std::chrono::duration<double, std::milli>(TraceClock::now() - t0).count(), expires);
            if (cancelled.load(std::memory_order_relaxed) || std::chrono::steady_clock::now() >= expires) {
                trace_frame("TAIL_ABANDON", frame, "restore_cancelled_or_lease_expired", 0, expires);
                return reset_prefix();
            }
            prepared->restored = restored;
            if (!restored) frame.kind = kBoundaryPrefixMiss;
        }
        frame.layer_begin = c.lo;
        frame.layer_end = c.hi;
        return send(frame);
    };

    for (;;) {
        if (!poll_prefix_head()) return false;
        if (prepared && (slot_state[(size_t) prepared->slot].cancelled.load(std::memory_order_relaxed) ||
                         std::chrono::steady_clock::now() >= prepared->expires)) {
            trace_frame("TAIL_ABANDON", prepared->proposal, "cancelled_or_lease_expired", 0, prepared->expires);
            if (!reset_prefix()) return false;
        }
        BoundaryFrame in;
        bool have_in = false;

        {
            std::unique_lock<std::mutex> lock(incoming_mu);
            if (!incoming.empty()) {
                std::vector<uint8_t> bytes = std::move(incoming.front());
                incoming.pop_front();
                lock.unlock();
                if (looks_like_boundary_frame(bytes)) {
                    if (!boundary_deserialize(bytes.data(), bytes.size(), in, err)) {
                        drop_frame(err.c_str());
                        continue;
                    }
                    trace_frame("RECV", in, "decoded");
                    if (boundary_is_prefix_control(in.kind)) {
                        if (!handle_prefix_control(in)) return false;
                        continue;
                    }
                    if (prepared || head) {
                        // Neither a proposal nor its echo authorizes a data frame before Start.
                        drop_frame("computation while a prefix attempt is prepared");
                        continue;
                    }
                    if (prefix_receiver) {
                        // Slot geometry and prompt progress are main-thread state. Only lookup takes the lock.
                        int slot;
                        {
                            std::lock_guard<std::mutex> state_lock(state_mu);
                            slot = find_slot(in.request_id);
                        }
                        if (slot >= 0) {
                            auto& st = slot_state[(size_t) slot];
                            if (st.snapshot && in.session_id != st.snapshot->track.session_id) {
                                drop_frame("work does not match the tracked snapshot session");
                                continue;
                            }
                            const bool supported_kind = in.kind == kBoundaryRequest || in.kind == kBoundaryPrompt ||
                                                        in.kind == kBoundaryRows || in.kind == kBoundaryEnd;
                            if (st.prefix_next_pos >= 0 && (!supported_kind || in.session_id != st.prefix_session ||
                                (in.kind != kBoundaryEnd && in.pos0 != st.prefix_next_pos) ||
                                (in.kind == kBoundaryRows && st.pf_n >= 0) ||
                                (in.kind == kBoundaryPrompt && st.pf_n < 0))) {
                                drop_frame("work does not match the started prefix attempt");
                                continue;
                            }
                        }
                    }
                    have_in = true;
                } else if (c.entry_bridge == nullptr) {
                    drop_frame("not a BoundaryFrame, and this stage has no bridge to read JSON from");
                    continue;
                } else {
                    GenFields gf;
                    std::string type;
                    if (!control_parse_gen(bytes, gf, type, err)) {
                        drop_frame(err.c_str());
                        continue;
                    }
                    if (gf.tokens.empty()) {
                        if (!control_send_error(link, gf.request_id, "invalid_request", "gen with no tokens", err))
                            return false;
                    } else {
                        uint64_t wire_id = 0;
                        if (!c.entry_bridge->admit(gf.request_id, gf.max_new, (size_t) std::max(1, c.batch),
                                                   gf.session_id, wire_id)) {
                            if (!control_send_error(link, gf.request_id, "batch_full", "no free slot for a new request",
                                                    err)) return false;
                        } else {
                            if (debug_wire) {
                                std::fprintf(stderr, "[wire-debug lo=%lld hi=%lld] GEN instance=%.256s "
                                             "request=%.256s wire_request=%llu session=%llu prompt_tokens=%zu\n",
                                             (long long)c.lo, (long long)c.hi, c.instance_id.c_str(), gf.request_id.c_str(),
                                             (unsigned long long)wire_id, (unsigned long long)gf.session_id, gf.tokens.size());
                                std::fflush(stderr);
                            }
                            const int64_t resume_at = prefix_head && !gf.frontend_instance_id.empty() ?
                                                      c.prefix_candidate(gf) : 0;
                            if (resume_at > 0 && resume_at < (int64_t) gf.tokens.size() &&
                                resume_at <= kBoundaryMaxFrameRows) {
                                BoundaryFrame proposal;
                                proposal.kind = kBoundaryPrefixPrepare;
                                proposal.request_id = wire_id;
                                proposal.session_id = gf.session_id;
                                proposal.prefix_origin = c.instance_id;
                                proposal.model_fingerprint = c.prefix_model_fingerprint;
                                proposal.layer_begin = c.lo;
                                proposal.layer_end = c.hi;
                                proposal.pos0 = proposal.rows = resume_at;
                                proposal.next_token.assign(gf.tokens.begin(), gf.tokens.begin() + resume_at);
                                int slot;
                                {
                                    std::lock_guard<std::mutex> state_lock(state_mu);
                                    slot = ensure_slot(wire_id);
                                }
                                if (slot < 0) { err = "worker: no slot for prefix preparation"; return false; }
                                const auto deadline = PrefixClock::now() + c.prefix_lease;
                                const auto& cancelled = slot_state[(size_t) slot].cancelled;
                                trace_frame("HEAD_RESTORE_BEGIN", proposal, "restore_backend", 0, deadline);
                                const auto t0 = TraceClock::now();
                                const bool restored = c.prefix_restore(slot, proposal, cancelled);
                                trace_frame("HEAD_RESTORE_END", proposal, restored ? "restored" : "miss_or_restore_failed",
                                            std::chrono::duration<double, std::milli>(TraceClock::now() - t0).count(), deadline);
                                if (restored) {
                                    head.emplace(HeadPrefix{std::move(gf), proposal, slot,
                                                 PrefixResumeBarrier(proposal, c.hi, c.prefix_tail_hi, deadline), false, false, deadline});
                                    if (!send(proposal)) return false;
                                } else {
                                    if (!reset(slot, err)) return false;
                                    if (cancelled.load(std::memory_order_relaxed)) {
                                        if (!control_send_error(link, gf.request_id, "cancelled", "request cancelled", err))
                                            return false;
                                        c.entry_bridge->release(wire_id);
                                        std::lock_guard<std::mutex> state_lock(state_mu);
                                        release_slot(wire_id);
                                    } else {
                                        if (!queue_gen(gf, wire_id, 0)) return false;
                                    }
                                }
                            } else {
                                if (!queue_gen(gf, wire_id, 0)) return false;
                            }
                        }
                    }
                }
            }
        }

        if (!have_in && !pending.empty()) {
            in = std::move(pending.front());
            pending.erase(pending.begin());
            have_in = true;
        }

        if (!have_in) {
            std::unique_lock<std::mutex> lock(incoming_mu);
            // Tectonic: bounded, not indefinite - an explicit cancel can mean no further frame for this
            // slot is ever coming (see drain_cancelled_slots's own comment), and only a periodic wake-up
            // gives that case a chance to be noticed and closed out instead of holding its slot forever.
            const bool woke_for_frame =
                incoming_cv.wait_for(lock, std::chrono::milliseconds(50),
                                      [&] { return !incoming.empty() || reader_done; });
            if (incoming.empty() && reader_done) {
                // A shutdown closes `link` itself to unblock the reader thread's recv_frame, so a
                // shutdown-caused close is the expected way this function ends, not a transport error.
                lock.unlock();
                if (shutdown_requested.load(std::memory_order_relaxed)) {
                    err.clear();
                    return true;
                }
                err = reader_err.empty() ? "worker: data connection closed" : reader_err;
                return false;
            }
            lock.unlock();
            // Prepared slots have a separate reset contract. The normal drain would release
            // the slot without clearing a partially restored backend state.
            if (!woke_for_frame && !prepared && !head && !drain_cancelled_slots()) return false;
            continue;   // something is in `incoming` now - the opportunistic check above picks it up
        }
        if (prefill && in.kind == kBoundaryRequest) {
            int slot = -1;
            bool resumed = false;
            {
                std::lock_guard<std::mutex> lock(state_mu);
                slot = find_slot(in.request_id);
                resumed = slot >= 0 && slot_state[(size_t) slot].prefix_next_pos >= 0;
                if (resumed && slot_state[(size_t) slot].pf_n >= 0) slot = -1;
                if (!resumed) slot = ensure_slot(in.request_id);
                if (slot >= 0) {
                    SlotState& st = slot_state[(size_t) slot];
                    st.pf_tokens.assign(in.next_token.begin(), in.next_token.end());
                    st.pf_n = in.rows;
                    st.pf_start = resumed ? in.pos0 : 0;
                    current_request_id = in.request_id;
                    have_current = true;
                }
            }
            if (slot < 0) {
                drop_frame("no free slot for a new request (kBoundaryRequest)");
                continue;
            }
            if (stats) ++stats->requests;
            if (!resumed && reset && !reset(slot, err)) return false;
            continue;
        }
        if (prefill && in.kind == kBoundaryPrompt && c.lo > 0) {
            // A split prompt can arrive one row per chunk (Metal). The request header, not
            // the chunk size or prefix capability, identifies the active assembly below.
            // Only this (single) thread ever inserts or erases by key, so taking the lock just for the
            // find and releasing it before prefill() - which can run for a while - is correct: nothing
            // else can erase this entry while it is in use below.
            SlotState* st = nullptr;
            {
                std::lock_guard<std::mutex> lock(state_mu);
                const int slot = find_slot(in.request_id);
                if (slot >= 0 && slot_state[(size_t) slot].pf_n >= 0) st = &slot_state[(size_t) slot];
            }
            if (st == nullptr && debug_wire) {
                std::fprintf(stderr, "[wire-debug lo=%lld hi=%lld] DROPPED kBoundaryPrompt chunk for request_id=%llu "
                             "- no kBoundaryRequest ever initialized this slot's pf_n\n",
                             (long long) c.lo, (long long) c.hi, (unsigned long long) in.request_id);
                std::fflush(stderr);
            }
            if (st != nullptr) {
                const BoundaryTensor* r = in.find("R");
                if (r == nullptr || r->rows != in.rows || r->elems_per_row <= 0) {
                    drop_frame("a prompt chunk frame carries no usable R");
                    continue;
                }
                if (st->prefix_next_pos >= 0 || st->snapshot) {
                    const int64_t received = st->pf_elems == 0 ? 0 : (int64_t) st->pf_rows.size() / st->pf_elems;
                    if (in.pos0 != st->pf_start + received || r->rows > st->pf_n - received ||
                        (st->pf_elems != 0 && st->pf_elems != r->elems_per_row)) {
                        drop_frame("tracked prompt chunk does not match its declared position or shape");
                        continue;
                    }
                }
                if (st->pf_elems == 0) st->pf_elems = r->elems_per_row;
                st->pf_rows.insert(st->pf_rows.end(), r->host, r->host + r->floats());
                if (st->prefix_next_pos >= 0) st->prefix_next_pos += r->rows;
                if (stats) { stats->positions += r->rows; stats->prompt_positions += r->rows; }
                if ((int64_t) st->pf_rows.size() / st->pf_elems < st->pf_n) continue;
                int slot = -1;
                {
                    std::lock_guard<std::mutex> lock(state_mu);
                    slot = find_slot(in.request_id);
                }
                if (slot < 0) { err = "worker: slot vanished mid-accumulation"; return false; }
                const auto t0 = std::chrono::steady_clock::now();
                const StageWorkerEmit no_emit = [](BoundaryFrame&) { return true; };
                const bool ok =
                    prefill(slot, st->pf_tokens.data(), st->pf_n, st->pf_start, st->pf_rows.data(), st->pf_elems,
                            &slot_state[(size_t) slot].cancelled, no_emit, err);
                if (stats) {
                    stats->prefill_ms +=
                        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
                    stats->prefill_tokens += st->pf_n;
                }
                {
                    // Accumulation for this request is done either way - but the slot (and its cancel flag)
                    // stays resident: the decode positions that follow under the same request_id still need
                    // it, which is why this clears the fields rather than releasing the slot.
                    std::lock_guard<std::mutex> lock(state_mu);
                    st->pf_n = -1; st->pf_rows.clear(); st->pf_elems = 0;
                }
                if (!ok) return false;
                note_prefill(*st, st->pf_start, st->pf_tokens.data(), (int64_t) st->pf_tokens.size());
                // No ack here: nothing downstream waits for one (entry sends the first decode frame right after
                // its own prefill, not after hearing from this stage), and the mesh relay forwards every
                // boundary-shaped frame it sees - a stray kBoundaryReady would reach entry's own dispatch and be
                // mistaken for a new position-0 request (found by running the real two-node case, not review).
                continue;
            }
        }
        // A prompt frame carries the whole prompt, so the chunking is the engine's rather than the wire's.
        if (prefill && in.kind == kBoundaryPrompt && (in.rows > 1 ||
            (prefix_head && (in.pos0 > 0 || c.prefix_capture)))) {
            int slot = -1;
            if (in.pos0 == 0) {
                {
                    std::lock_guard<std::mutex> lock(state_mu);
                    slot = ensure_slot(in.request_id);
                    if (slot >= 0) {
                        current_request_id = in.request_id;
                        have_current = true;
                    }
                }
                if (slot < 0) {
                    drop_frame("no free slot for a new request (whole-prompt)");
                    continue;
                }
                if (stats) ++stats->requests;
                if (reset && !reset(slot, err)) return false;
            } else {
                std::lock_guard<std::mutex> lock(state_mu);
                slot = find_slot(in.request_id);
            }
            if (slot < 0) {
                drop_frame("a prompt frame continues a request this stage never started");
                continue;
            }
            auto emit = [&](BoundaryFrame& f) {
                // kBoundaryRequest (the accumulation header a split prefill sends once, before any rows) is the
                // one kind this prompt path emits itself rather than defaulting - everything else is the same
                // prompt rows, chunk by chunk.
                if (f.kind != kBoundaryRequest) f.kind = kBoundaryPrompt;
                else if (prefix_head && in.pos0 > 0) f.pos0 = in.pos0;
                f.request_id = in.request_id;
                f.session_id = in.session_id;
                f.layer_begin = c.lo;
                f.layer_end = c.hi;
                return send(f);
            };
            const auto t_prefill = std::chrono::steady_clock::now();
            const bool prefill_ok = prefill(slot, in.next_token.data(), in.rows, in.pos0, nullptr, 0,
                                            &slot_state[(size_t) slot].cancelled, emit, err);
            if (debug_wire) {
                std::fprintf(stderr, "[wire-debug lo=%lld hi=%lld] prefill() call site returned ok=%d err=%s\n",
                             (long long) c.lo, (long long) c.hi, (int) prefill_ok, err.c_str());
                std::fflush(stderr);
            }
            if (!prefill_ok) {
                if (err == "cancelled") {
                    std::string tectonic_id;
                    if (c.prefix_capture && c.entry_bridge && c.entry_bridge->resolve(in.request_id, tectonic_id)) {
                        if (!finish_snapshot(in.request_id, false) ||
                            !control_send_error(link, tectonic_id, "cancelled", "request cancelled", err)) return false;
                        c.entry_bridge->release(in.request_id);
                    }
                    // The upstream abandoned this request mid-prefill. Stop this slot, free it, and keep
                    // the engine - dying here would take every other in-flight request with it.
                    std::fprintf(stderr, "worker: prefill of request_id=%llu stopped early (cancelled)\n",
                                 (unsigned long long) in.request_id);
                    std::fflush(stderr);
                    {
                        std::lock_guard<std::mutex> lock(state_mu);
                        release_slot(in.request_id);
                    }
                    // Tombstone unconditionally, not just when prefix_capture is on: the engine's own
                    // internal chunking (see the comment above this block - "the chunking is the engine's
                    // rather than the wire's") can have already emitted later-position frames before this
                    // prefill() call noticed the cancel flag and returned early, exactly the same
                    // already-in-flight-continuation race the 2026-11-29 fix above covers for decode. The
                    // previous unconditional forget_cancelled() right after release_slot undid that for
                    // every request that did not use prefix_capture - the common case - leaving decode's
                    // "no slot and no tombstone" fatal path reachable the moment one of those already-sent
                    // frames arrived after this release. Let the bounded LRU in remember_cancelled() age
                    // this out instead of forgetting it here ourselves.
                    remember_cancelled(in.request_id);
                    err.clear();
                    continue;
                }
                abort_failed_head(in.request_id);
                return false;
            }
            note_prefill(slot_state[(size_t) slot], in.pos0, in.next_token.data(), in.rows);
            if (stats) {
                stats->positions += in.rows;
                stats->prompt_positions += in.rows;
                stats->prefill_ms +=
                    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_prefill).count();
                stats->prefill_tokens += in.rows;
            }
            continue;
        }
        if (in.kind == kBoundaryEnd) {
            // END closes one request, not the engine: a resident stage serves the next request without reloading.
            // Arriving here at entry is always a downstream stage's own cancellation (a normal finish is entry's
            // own call - see the ring-closing branch above, which sends kBoundaryEnd onward but never receives it
            // back): the client is still on an open connection waiting for something, so tell it.
            if (c.entry_bridge != nullptr && c.lo == 0) {
                std::string tectonic_id;
                if (c.entry_bridge->resolve(in.request_id, tectonic_id)) {
                    if (!finish_snapshot(in.request_id, false)) return false;
                    if (!control_send_error(link, tectonic_id, "cancelled", "request cancelled", err)) return false;
                    c.entry_bridge->release(in.request_id);
                }
            }
            {
                std::lock_guard<std::mutex> lock(state_mu);
                release_slot(in.request_id);
            }
            forget_cancelled(in.request_id);
            if (stats) {
                std::fprintf(stderr,
                             "WDONE requests=%lld lo=%lld hi=%lld positions=%lld prompt_positions=%lld "
                             "compute_ms=%.1f net_send_ms=%.1f net_recv_ms=%.1f net_out_bytes=%lld "
                             "net_in_bytes=%lld experts_streamed=%lld file_read_bytes=%lld prefill_ms=%.1f prefill_tokens=%lld prefill_chunks=%lld prefill_experts=%lld prefill_resident=%lld prefill_host_ms=%.1f\n",
                             (long long) stats->requests, (long long) c.lo, (long long) c.hi,
                             (long long) stats->positions, (long long) stats->prompt_positions, stats->compute_ms,
                             stats->net_send_ms, stats->net_recv_ms, (long long) stats->net_out_bytes,
                             (long long) stats->net_in_bytes, (long long) stats->experts_streamed,
                             (long long) stats->file_read_bytes,
                             stats->prefill_ms, (long long) stats->prefill_tokens, (long long) stats->prefill_chunks, (long long) stats->prefill_experts,
                             (long long) stats->prefill_resident, stats->prefill_host_ms);
                std::fflush(stderr);
            }
            continue;
        }
        if (in.rows != 1) {
            drop_frame("a decode frame carried more than one position");
            continue;
        }
        int slot = -1;
        if (in.pos0 == 0) {                       // position 0 is where a request begins
            {
                std::lock_guard<std::mutex> lock(state_mu);
                slot = ensure_slot(in.request_id);
                if (slot >= 0) {
                    current_request_id = in.request_id;
                    have_current = true;
                }
            }
            if (slot < 0) { err = "worker: no free slot for a new request (position 0)"; return false; }
            if (stats) ++stats->requests;
            if (reset && !reset(slot, err)) return false;
        }
        // Tectonic: the cancellation checkpoint, at the same granularity as --serve's sl.stop (after every
        // produced token, not once per batch - see docs/FORK_LOG.md). Per-request_id now (wire v4), but see
        // the per-request state block's comment on `current_request_id`: a cancel from the signal connection
        // can still only target "whatever I am computing right now", because that connection names a string
        // id this loop cannot resolve on its own. `current_request_id` has to move to THIS position on every
        // iteration, not just at pos0 == 0 - "whatever I am computing right now" means the position about to
        // be computed, and with more than one request_id now able to appear on the same connection (wire
        // v4), a later request's non-zero positions must not leave an earlier request looking "current".
        bool was_cancelled = false;
        {
            std::lock_guard<std::mutex> lock(state_mu);
            current_request_id = in.request_id;
            have_current = true;
            if (slot < 0) slot = find_slot(in.request_id);
            if (slot >= 0) was_cancelled = slot_state[(size_t) slot].cancelled.exchange(false, std::memory_order_relaxed);
        }
        if (slot < 0) {
            if (was_cancelled_before(in.request_id)) {
                // The request was cancelled while this continuation was already in flight. It is stale,
                // not a protocol error: drop it exactly like the prompt-chunk branch drops a chunk for a
                // slot it no longer tracks. Logged because this is the case that used to kill the stage.
                std::fprintf(stderr,
                             "worker: dropped a position for cancelled request %llu at pos %lld "
                             "(continuation was already in flight when the cancel landed)\n",
                             (unsigned long long) in.request_id, (long long) in.pos0);
                std::fflush(stderr);
                continue;
            }
            std::fprintf(stderr,
                         "worker: a position refuses to continue request %llu at pos %lld "
                         "(no slot and no tombstone: genuinely never started)\n",
                         (unsigned long long) in.request_id, (long long) in.pos0);
            err = "worker: a position continues a request this stage never started";
            return false;
        }
        if (was_cancelled) {
            // The entry bridge gets the real answer here (JSON `error{code:"cancelled"}`, the contract's
            // actual shape) instead of the known wire-level gap below: it knows which request_ids are its
            // own, so it does not need a new BoundaryKind to tell a cancellation apart from a normal finish.
            std::string tectonic_id;
            if (c.entry_bridge != nullptr && c.entry_bridge->resolve(in.request_id, tectonic_id)) {
                if (!finish_snapshot(in.request_id, false)) return false;
                if (!control_send_error(link, tectonic_id, "cancelled", "request cancelled", err)) return false;
                c.entry_bridge->release(in.request_id);
                std::fprintf(stderr, "worker: cancelled request %llu (%s) at position %lld\n",
                             (unsigned long long) in.request_id, tectonic_id.c_str(), (long long) in.pos0);
            } else {
                // No bridge, or a request_id it does not recognize (a non-entry stage, or a legacy
                // unbridged caller): kBoundaryEnd is the only "this request is over" frame the wire has, so
                // a cancelled request looks the same on the wire as a normally-finished one to whatever is
                // downstream of this engine - the contract's `error` with a cancellation code is a
                // JSON-connection concept this path does not reach (same open question as the
                // handshake-vs-BoundaryFrame one in StageWorkerConfig's comment, for a non-entry stage).
                BoundaryFrame cancel_end;
                cancel_end.kind = kBoundaryEnd;
                cancel_end.request_id = in.request_id;
                cancel_end.session_id = in.session_id;
                cancel_end.rows = 1;
                cancel_end.pos0 = in.pos0;
                cancel_end.layer_begin = c.lo;
                cancel_end.layer_end = c.hi;
                if (!send(cancel_end)) return false;
                std::fprintf(stderr, "worker: cancelled request %llu at position %lld\n",
                             (unsigned long long) in.request_id, (long long) in.pos0);
            }
            remember_cancelled(in.request_id);
            std::lock_guard<std::mutex> lock(state_mu);
            release_slot(in.request_id);
            continue;
        }
        if (c.entry_bridge != nullptr && c.lo == 0 && in.layer_begin > 0) {
            // A split entry's own locally-synthesized frames (prompt_part, first_decode) never set
            // layer_begin, so layer_begin > 0 here can only mean this came back off the wire: the ring
            // closed, and in.next_token[0] is the real stage's real sampled token, not something to embed
            // and forward again as-is. Report it, then (if more are wanted) re-embed it at the next
            // position - this is the split counterpart of the n_tensors == 0 check below, which only a
            // single-stage deployment's self-loop ever hits.
            const int32_t sampled = in.next_token.empty() ? -1 : in.next_token[0];
            std::string tectonic_id;
            if (!c.entry_bridge->resolve(in.request_id, tectonic_id)) {
                err = "worker: entry bridge lost request_id " + std::to_string(in.request_id);
                return false;
            }
            // An EOS token is a control signal, not content: it is never reported as a delta or kept in
            // the completion (same as a real model-serving API) - peek the completion instead of
            // recording this token into it, and stop the same way max_new's own "!more" already does.
            const bool eos = c.is_eos && c.is_eos(sampled);
            std::vector<int32_t> tokens_so_far;
            bool more;
            if (eos) {
                c.entry_bridge->tokens_so_far(in.request_id, tokens_so_far);
                more = false;
                if (tokens_so_far.empty()) {
                    // DIAG 2027-01-01: the split/ring-closing counterpart of the same check in the
                    // out.n_tensors==0 branch below - see its comment for what this is investigating.
                    std::fprintf(stderr,
                                 "DIAG queue_gen(ring): request %llu (%s) reached eos with zero tokens "
                                 "produced (sampled=%d, pos0=%lld)\n",
                                 (unsigned long long) in.request_id, tectonic_id.c_str(), sampled,
                                 (long long) in.pos0);
                    std::fflush(stderr);
                }
            } else {
                more = c.entry_bridge->record_token(in.request_id, sampled, tokens_so_far);
                if (!control_send_delta(link, tectonic_id, sampled, err)) return false;
            }
            if (!more) {
                auto& st = slot_state[(size_t) slot];
                if (st.snapshot) {
                    bool cancel_won;
                    {
                        std::lock_guard<std::mutex> lock(state_mu);
                        cancel_won = st.cancelled.load(std::memory_order_relaxed);
                        if (!cancel_won) st.completion_claimed = true;
                    }
                    if (cancel_won) {
                        if (!finish_snapshot(in.request_id, false) ||
                            !control_send_error(link, tectonic_id, "cancelled", "request cancelled", err)) return false;
                        c.entry_bridge->release(in.request_id);
                        remember_cancelled(in.request_id);
                        std::lock_guard<std::mutex> lock(state_mu);
                        release_slot(in.request_id);
                        continue;
                    }
                }
                PromptTokenStats prompt_stats;
                const bool measured = st.snapshot && st.snapshot->sampled;
                if (measured) {
                    prompt_stats.reused = (int64_t) st.snapshot->reused;
                    // The last prompt token is always evaluated as the first verifier input.
                    prompt_stats.computed = st.snapshot->track.pos0 + 1 - prompt_stats.reused;
                }
                if (!control_send_done(link, tectonic_id, tokens_so_far, err, measured ? &prompt_stats : nullptr))
                    return false;
                if (!finish_snapshot(in.request_id, true)) return false;
                c.entry_bridge->release(in.request_id);
                // Tell the downstream too: it has no entry bridge and no other way to learn this request is
                // over, and with a resident slot per request (not reallocated per call) its slot would stay
                // held forever otherwise - found by running a second request right after the first, which
                // the held slot then refused outright.
                BoundaryFrame end_frame;
                end_frame.kind = kBoundaryEnd;
                end_frame.request_id = in.request_id;
                end_frame.session_id = in.session_id;
                end_frame.rows = 1;
                end_frame.layer_begin = c.lo;
                end_frame.layer_end = c.hi;
                if (!send(end_frame)) return false;
                std::lock_guard<std::mutex> lock(state_mu);
                release_slot(in.request_id);
                continue;
            }
            in.pos0 += 1;
            in.next_token.assign(1, sampled);
            in.layer_begin = 0;
        }
        const int32_t token = in.next_token.empty() ? -1 : in.next_token[0];
        auto& computed_slot = slot_state[(size_t) slot];
        auto* snapshot = computed_slot.snapshot ? &*computed_slot.snapshot : nullptr;
        const bool at_capture = snapshot && !snapshot->captured && snapshot->input_matched &&
                                in.kind == kBoundaryRows && in.pos0 == snapshot->track.pos0 &&
                                snapshot->committed == snapshot->track.next_token.size();
        if (at_capture) {
            snapshot->captured = true;
            snapshot->publish = c.prefix_capture(slot, snapshot->track);
        }
        const auto t0 = std::chrono::steady_clock::now();
        BoundaryFrame out;
        if (!compute(slot, c.lo > 0 ? &in : nullptr, token, in.pos0, out, err)) {
            abort_failed_head(in.request_id);
            return false;
        }
        if (at_capture) snapshot->sampled = true;
        if (in.kind == kBoundaryPrompt) note_prefill(computed_slot, in.pos0, &token, 1);
        if (computed_slot.prefix_next_pos >= 0) ++computed_slot.prefix_next_pos;
        if (stats) {
            stats->compute_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            ++stats->positions;
            if (in.kind == kBoundaryPrompt) ++stats->prompt_positions;
        }
        // Carry the prompt/decode distinction downstream: a stage that reported every position as decode would
        // make any prefill accounting wrong, and the difference travels only in the kind. request_id travels
        // the same way: every stage passes it through unchanged (wire v4), never renumbers it.
        out.kind = in.kind == kBoundaryPrompt ? kBoundaryPrompt : kBoundaryRows;
        out.request_id = in.request_id;
        out.session_id = in.session_id;
        out.pos0 = in.pos0;
        out.rows = 1;
        out.layer_begin = c.lo;
        out.layer_end = c.hi;
        if (c.entry_bridge != nullptr && c.lo == 0 && out.n_tensors == 0 && out.kind == kBoundaryPrompt) {
            // A silent prompt position the entry bridge synthesized to seed state (see its gen-handling
            // comment on the n == 2 case): not a real generated token, so nothing to report and nowhere
            // real to forward it to in a single-stage deployment - just move on to whatever comes next
            // (already queued in `pending`, or the wire).
            continue;
        }
        if (c.entry_bridge != nullptr && c.lo == 0 && out.n_tensors == 0) {
            // A tensor-free kBoundaryRows output at the entry stage is a genuinely sampled token:
            // compute_stage only skips boundary_capture when this stage owns the exit (see generate.cpp).
            // See entry_bridge.hpp's header comment for why this check is only correct for a single-stage
            // (non-split) deployment - a real split's ring-closing token is not handled here.
            const int32_t sampled = out.next_token.empty() ? -1 : out.next_token[0];
            std::string tectonic_id;
            if (!c.entry_bridge->resolve(in.request_id, tectonic_id)) {
                err = "worker: entry bridge lost request_id " + std::to_string(in.request_id);
                return false;
            }
            // See the split-stage ring-closing branch above for why EOS skips record_token/delta.
            const bool eos = c.is_eos && c.is_eos(sampled);
            std::vector<int32_t> tokens_so_far;
            bool more;
            if (eos) {
                c.entry_bridge->tokens_so_far(in.request_id, tokens_so_far);
                more = false;
                if (tokens_so_far.empty()) {
                    // DIAG 2027-01-01: this is the exact "completion_tokens=0, finish=stop" symptom under
                    // investigation - the very first decode position this request ever reached produced a
                    // token is_eos() accepts, before a single real token was recorded. sampled itself (not
                    // just "eos==true") is what a caller needs to tell "real eos id was genuinely computed"
                    // apart from "sampled was some other sentinel value (e.g. -1, out.next_token left
                    // empty) that coincidentally is not an eos id but also never got here to be logged" -
                    // see the out.n_tensors==0 branch just above this one for how sampled is derived.
                    std::fprintf(stderr,
                                 "DIAG queue_gen: request %llu (%s) reached eos with zero tokens produced "
                                 "(sampled=%d, pos0=%lld)\n",
                                 (unsigned long long) in.request_id, tectonic_id.c_str(), sampled,
                                 (long long) in.pos0);
                    std::fflush(stderr);
                }
            } else {
                more = c.entry_bridge->record_token(in.request_id, sampled, tokens_so_far);
                if (!control_send_delta(link, tectonic_id, sampled, err)) return false;
            }
            if (!more) {
                if (!control_send_done(link, tectonic_id, tokens_so_far, err)) return false;
                c.entry_bridge->release(in.request_id);
                std::lock_guard<std::mutex> lock(state_mu);
                release_slot(in.request_id);
                continue;
            }
            // Feed the sampled token back as the next position's input - the old Python daemon prototype's
            // echo loop used to do exactly this from outside the process; the Go daemon does not speak
            // BoundaryFrame to do it, so the engine does it here instead. See entry_bridge.hpp's EOS scope
            // cut for what this does not check before continuing (only max_new, no EOS token detection).
            BoundaryFrame next_in;
            next_in.kind = kBoundaryRows;
            next_in.request_id = in.request_id;
            next_in.session_id = in.session_id;
            next_in.pos0 = in.pos0 + 1;
            next_in.rows = 1;
            next_in.next_token.assign(1, sampled);
            pending.push_back(std::move(next_in));
            continue;
        }
        if (!send(out)) return false;
    }
    if (stats) {
        std::fprintf(stderr,
                     "WDONE requests=%lld lo=%lld hi=%lld positions=%lld prompt_positions=%lld compute_ms=%.1f "
                     "net_send_ms=%.1f net_recv_ms=%.1f net_out_bytes=%lld net_in_bytes=%lld "
                     "experts_streamed=%lld file_read_bytes=%lld prefill_ms=%.1f prefill_tokens=%lld prefill_chunks=%lld prefill_experts=%lld prefill_resident=%lld prefill_host_ms=%.1f\n",
                     (long long) stats->requests, (long long) c.lo, (long long) c.hi, (long long) stats->positions,
                     (long long) stats->prompt_positions, stats->compute_ms, stats->net_send_ms, stats->net_recv_ms,
                     (long long) stats->net_out_bytes, (long long) stats->net_in_bytes,
                     (long long) stats->experts_streamed, (long long) stats->file_read_bytes,
                     stats->prefill_ms, (long long) stats->prefill_tokens, (long long) stats->prefill_chunks,
                     (long long) stats->prefill_experts, (long long) stats->prefill_resident, stats->prefill_host_ms);
        std::fflush(stderr);
    }
    return true;
}
} // namespace strata::program
