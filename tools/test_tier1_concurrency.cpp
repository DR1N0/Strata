// Copyright (c) 2026 the Tectonic contributors (MIT).
//
// test_tier1_concurrency.cpp - a real two-process-shaped, CPU-only runtime check of wire v4's per-request
// isolation (stage_worker.hpp) and the entry bridge (entry_bridge.hpp, control_wire.hpp's gen/delta/done).
// No GPU, no model: stage_worker_run runs in its own thread with fake compute/reset/prefill callbacks, and
// this file plays the daemon on real TCP sockets, exactly as it would across a real process boundary - the
// two are not in the same call stack, only the same address space, which is why this is a meaningful check
// of the socket-level protocol and not just a function call.
//
// Build (POSIX, from the repository root):
//   clang++ -std=c++20 -O1 -I engine/include -I engine/third_party -I engine/src/program \
//       -pthread tools/test_tier1_concurrency.cpp engine/src/core/boundary_wire.cpp \
//       engine/src/core/boundary_socket.cpp engine/src/core/control_wire.cpp engine/src/core/entry_bridge.cpp \
//       -o /tmp/test_tier1
//
// Section A: two request_ids interleaved on one connection to a non-bridged (interior-style) stage -
// proves wire v4's per-request map (stage_worker.hpp) does not let them corrupt each other, and that
// cancelling one does not affect the other.
// Section B: the entry bridge end-to-end over real sockets - a multi-token gen, its done, a second gen
// queued during the first and admitted after it frees up, a one-token gen, and its cancellation.
// Section C: EntryBridge::admit's capacity limit, directly - section B's integration never drives this
// branch (see its comment on why), so this is what actually exercises "a request over capacity is
// refused", with no socket in the way to obscure whether the check itself is correct.
// Section D: a REAL two-stage chain (two independent stage_worker_run instances, two real request_ids,
// each with its own resident slot at each stage), with an artificial "network transit" delay standing in
// for a real inter-machine hop. Proves ACTUAL temporal overlap - stage A computing request 2's position
// while request 1's frame is sitting in the (simulated) transit delay elsewhere - with timestamps, not
// just eventual correctness (which sections A-C already cover).
#include "prefix_resume_barrier.hpp"
#include "stage_worker.hpp"
#include "strata/core/control_wire.hpp"
#include "strata/core/entry_bridge.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <nlohmann/json.hpp>
#include <thread>
#include <unordered_map>
#include <vector>

using namespace strata::core;
using namespace strata::program;
using json = nlohmann::json;

namespace {

int g_checks = 0, g_failed = 0;
void check(bool ok, const std::string& what) {
    ++g_checks;
    if (!ok) {
        ++g_failed;
        std::fprintf(stderr, "  FAIL  %s\n", what.c_str());
    } else {
        std::fprintf(stderr, "  ok    %s\n", what.c_str());
    }
}

// Server-side hello handshake, played from the daemon's side. Reuses control_wire.hpp's generic
// (direction-agnostic) hello functions. Split from reading `ready` on purpose: the engine (stage_worker_run)
// completes BOTH connections' hello exchanges before it ever sends `ready` (on the data connection only,
// at the very end) - a daemon that tried to read `ready` right after the data hello, before also accepting
// and handshaking the signal connection, would deadlock against the engine waiting on exactly that.
bool daemon_hello(BoundarySocket& sock, const std::string& want_instance, int64_t lo, int64_t hi) {
    HelloFields hello;
    std::string type, err;
    if (!control_recv_hello(sock, hello, type, err)) {
        std::fprintf(stderr, "daemon: recv hello: %s\n", err.c_str());
        return false;
    }
    if (hello.instance_id != want_instance || hello.layer_begin != lo || hello.layer_end != hi) {
        std::fprintf(stderr, "daemon: hello mismatch\n");
        return false;
    }
    return control_send_hello_ok(sock, want_instance, err);
}

bool daemon_recv_ready(BoundarySocket& sock) {
    std::vector<uint8_t> bytes;
    std::string err;
    if (!sock.recv_frame(bytes, err, 1 << 20)) {
        std::fprintf(stderr, "daemon: recv ready: %s\n", err.c_str());
        return false;
    }
    json j = json::parse(bytes.begin(), bytes.end());
    return j.value("type", std::string()) == "ready";
}

// ---- Section A: wire-level concurrency on a non-bridged (interior-style) stage --------------------------

void section_a() {
    std::fprintf(stderr, "[section A: wire v4 per-request isolation, no entry bridge]\n");

    BoundarySocket data_listener, signal_listener;
    int data_port = 0, signal_port = 0;
    std::string err;
    check(data_listener.listen_on(0, data_port, err), "A: data listener bound");
    check(signal_listener.listen_on(0, signal_port, err), "A: signal listener bound");

    StageWorkerConfig cfg;
    cfg.worker_data_port = data_port;
    cfg.worker_signal_port = signal_port;
    cfg.instance_id = "test-a";
    cfg.lo = 0;
    cfg.hi = 1;   // irrelevant to the fake compute below, just has to be consistent
    // 2 resident slots: this section runs requests 100 and 200 concurrently, each needing its own slot
    // (ADR 0005 addendum) - leaving this at the default of 1 would make ensure_slot() refuse the second
    // request outright (no free slot), which is exactly what happened the first time this test ran.
    cfg.batch = 2;

    // Fake compute: deterministic, no tensors (behaves like an exit-owning stage so the generic per-position
    // path is exercised without needing prefill's chunk machinery). output token = input token + 1.
    std::atomic<int> reset_calls{0};
    StageWorkerCompute compute = [](int, const BoundaryFrame*, int32_t token, int64_t, BoundaryFrame& out,
                                    std::string&) {
        out.next_token.assign(1, token + 1);
        out.n_tensors = 0;
        return true;
    };
    StageWorkerReset reset = [&reset_calls](int, std::string&) { ++reset_calls; return true; };
    StageWorkerPrefill prefill = nullptr;   // not exercised in section A; section B exercises it

    std::string worker_err;
    StageWorkerStats stats;
    std::thread worker([&] {
        stage_worker_run(cfg, compute, reset, prefill, &stats, worker_err);
    });

    BoundarySocket data_conn, signal_conn;
    check(data_listener.accept_one(data_conn, err), "A: data connection accepted");
    check(daemon_hello(data_conn, "test-a", 0, 1), "A: data hello");
    check(signal_listener.accept_one(signal_conn, err), "A: signal connection accepted");
    check(daemon_hello(signal_conn, "test-a", 0, 1), "A: signal hello");
    check(daemon_recv_ready(data_conn), "A: ready");

    auto send_frame = [&](BoundaryFrame f) {
        std::vector<uint8_t> bytes;
        std::string serr;
        if (!boundary_serialize(f, bytes, serr)) { check(false, "A: serialize: " + serr); return; }
        if (!data_conn.send_frame(bytes, serr)) check(false, "A: send: " + serr);
    };
    auto recv_frame = [&]() -> BoundaryFrame {
        std::vector<uint8_t> bytes;
        std::string rerr;
        BoundaryFrame f;
        if (!data_conn.recv_frame(bytes, rerr, 1 << 20)) { check(false, "A: recv: " + rerr); return f; }
        if (!boundary_deserialize(bytes.data(), bytes.size(), f, rerr)) check(false, "A: deserialize: " + rerr);
        return f;
    };

    // Two requests' first positions, interleaved: 100 then 200, replying to whichever arrives. A single
    // shared-state implementation (pre wire-v4) would have request 200's position silently take over
    // request 100's bookkeeping; request_id-keyed state must not.
    BoundaryFrame req100;
    req100.kind = kBoundaryRows; req100.request_id = 100; req100.pos0 = 0; req100.rows = 1;
    req100.next_token = {10};
    send_frame(req100);
    BoundaryFrame out100a = recv_frame();
    check(out100a.request_id == 100 && out100a.next_token[0] == 11, "A: request 100 position 0 -> 11, tagged 100");

    BoundaryFrame req200;
    req200.kind = kBoundaryRows; req200.request_id = 200; req200.pos0 = 0; req200.rows = 1;
    req200.next_token = {50};
    send_frame(req200);
    BoundaryFrame out200a = recv_frame();
    check(out200a.request_id == 200 && out200a.next_token[0] == 51, "A: request 200 position 0 -> 51, tagged 200");

    // Advance 100 again - its own position 1, unrelated to 200's state.
    BoundaryFrame req100b;
    req100b.kind = kBoundaryRows; req100b.request_id = 100; req100b.pos0 = 1; req100b.rows = 1;
    req100b.next_token = {11};
    send_frame(req100b);
    BoundaryFrame out100b = recv_frame();
    check(out100b.request_id == 100 && out100b.next_token[0] == 12, "A: request 100 position 1 -> 12, tagged 100");

    check(reset_calls.load() == 2, "A: reset() called exactly once per request (100 and 200), not per frame");

    // Cancel request 100 via the signal connection; request 200 must be unaffected. No further frame for
    // 100 is ever sent - a real explicit cancel means the upstream has already stopped sending once it
    // cancelled on its own side (docs/FORK_LOG.md, 2026-11-21: a tail-side slot found wedged forever by
    // real cross-machine testing because the old per-position was_cancelled check only ever ran when a
    // frame for THAT SAME request_id arrived). The idle-wait's own periodic sweep (not a subsequent frame)
    // must be what closes this out; recv_frame() blocks until it does.
    {
        json cancel;
        cancel["type"] = "cancel";
        cancel["request_id"] = "doesnt-matter-the-wire-id-is-what-matters";
        // The signal connection's cancel targets "whichever request_id the main loop is currently on" -
        // see stage_worker.hpp's comment on current_request_id. The last position processed was request
        // 100's (pos0=1), so a cancel landing now must hit 100, not 200 - this is exactly the real
        // constraint documented there, and this test exercises it rather than asserting around it.
        const std::string text = cancel.dump();
        std::vector<uint8_t> bytes(text.begin(), text.end());
        std::string serr;
        check(signal_conn.send_frame(bytes, serr), "A: cancel sent on signal connection");
    }
    BoundaryFrame cancelled = recv_frame();
    check(cancelled.kind == kBoundaryEnd && cancelled.request_id == 100,
          "A: request 100 cancelled with no further frame for it ever sent (kBoundaryEnd, tagged 100)");

    // Request 200 keeps going, unaffected by 100's cancellation.
    BoundaryFrame req200b;
    req200b.kind = kBoundaryRows; req200b.request_id = 200; req200b.pos0 = 1; req200b.rows = 1;
    req200b.next_token = {51};
    send_frame(req200b);
    BoundaryFrame out200b = recv_frame();
    check(out200b.request_id == 200 && out200b.next_token[0] == 52,
         "A: request 200 position 1 -> 52 AFTER 100 was cancelled - unaffected");

    // Clean shutdown.
    {
        json sd; sd["type"] = "shutdown"; sd["deadline_ms"] = 2000;
        const std::string text = sd.dump();
        std::vector<uint8_t> bytes(text.begin(), text.end());
        std::string serr;
        signal_conn.send_frame(bytes, serr);
    }
    worker.join();
    check(worker_err.empty(), "A: stage_worker_run returned cleanly: " + worker_err);
}

// ---- Section B: the entry bridge end to end --------------------------------------------------------

void section_b() {
    std::fprintf(stderr, "[section B: entry bridge gen/delta/done/error]\n");

    BoundarySocket data_listener, signal_listener;
    int data_port = 0, signal_port = 0;
    std::string err;
    check(data_listener.listen_on(0, data_port, err), "B: data listener bound");
    check(signal_listener.listen_on(0, signal_port, err), "B: signal listener bound");

    EntryBridge bridge;
    StageWorkerConfig cfg;
    cfg.worker_data_port = data_port;
    cfg.worker_signal_port = signal_port;
    cfg.instance_id = "test-b";
    cfg.lo = 0;
    cfg.hi = 1;   // single-stage: owns the whole (fake) model
    cfg.entry_bridge = &bridge;

    std::vector<std::string> prefill_calls;   // records what prefill() was handed, for the split-point check
    std::vector<std::string> trace;
    // The entry bridge self-feeds a sampled token straight back as the next position's input (see
    // stage_worker.hpp) with no real network or compute delay in between, so a cancellation test needs
    // SOME per-position cost or the decode loop finishes before a signal sent from another thread has any
    // chance to land. A real engine has real compute time here; this fake needs to simulate having it.
    StageWorkerCompute compute = [&](int, const BoundaryFrame*, int32_t token, int64_t pos, BoundaryFrame& out,
                                    std::string&) {
        trace.push_back("compute@" + std::to_string(pos) + ":" + std::to_string(token));
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        out.next_token.assign(1, token + 1);
        out.n_tensors = 0;
        return true;
    };
    StageWorkerReset reset = [&](int, std::string&) { trace.push_back("reset"); return true; };
    StageWorkerPrefill prefill = [&](int, const int32_t* tokens, int64_t n, int64_t pos, const float*, int64_t,
                                     const std::atomic<bool>*, const StageWorkerEmit&, std::string&) {
        std::string s;
        for (int64_t i = 0; i < n; ++i) s += std::to_string(tokens[i]) + ",";
        prefill_calls.push_back(s);
        trace.push_back("prefill@" + std::to_string(pos) + ":" + s);
        return true;
    };

    std::string worker_err;
    StageWorkerStats stats;
    std::thread worker([&] { stage_worker_run(cfg, compute, reset, prefill, &stats, worker_err); });

    BoundarySocket data_conn, signal_conn;
    check(data_listener.accept_one(data_conn, err), "B: data connection accepted");
    check(daemon_hello(data_conn, "test-b", 0, 1), "B: data hello");
    check(signal_listener.accept_one(signal_conn, err), "B: signal connection accepted");
    check(daemon_hello(signal_conn, "test-b", 0, 1), "B: signal hello");
    check(daemon_recv_ready(data_conn), "B: ready");

    auto send_json = [&](BoundarySocket& sock, const json& j) {
        const std::string text = j.dump();
        std::vector<uint8_t> bytes(text.begin(), text.end());
        std::string serr;
        if (!sock.send_frame(bytes, serr)) check(false, "B: send json: " + serr);
    };
    auto recv_json = [&]() -> json {
        std::vector<uint8_t> bytes;
        std::string rerr;
        if (!data_conn.recv_frame(bytes, rerr, 1 << 20)) { check(false, "B: recv json: " + rerr); return json(); }
        return json::parse(bytes.begin(), bytes.end());
    };

    // Resume is not enabled on this worker. In particular, a reset control must not look like a
    // single-position compute frame at pos0=0 and take the only slot ahead of the following gen.
    BoundaryFrame disabled_reset;
    disabled_reset.kind = kBoundaryPrefixReset;
    disabled_reset.request_id = 9000;
    disabled_reset.session_id = 42;
    disabled_reset.prefix_origin = "stage-0-previous-instance";
    disabled_reset.rows = 1;
    disabled_reset.next_token = {-1};
    std::vector<uint8_t> reset_bytes;
    check(boundary_serialize(disabled_reset, reset_bytes, err) && data_conn.send_frame(reset_bytes, err),
          "B: sent prefix control to a worker without resume enabled");

    // Separate completed requests, same session and an exact extension of the first prompt.
    for (const auto& pair : {std::pair{"baseline-a", std::vector<int>{21, 22, 23, 24}},
                             std::pair{"baseline-b", std::vector<int>{21, 22, 23, 24, 25, 26}}}) {
        send_json(data_conn, {{"type", "gen"}, {"request_id", pair.first}, {"session_id", 42},
                              {"tokens", pair.second}, {"max_new", 1}});
        const auto delta = recv_json();
        const auto done = recv_json();
        check(delta.value("type", "") == "delta" && delta.value("request_id", "") == pair.first &&
              delta.value("token", -1) == pair.second.back() + 1, "R5 baseline: final prompt-token prediction");
        check(done.value("type", "") == "done" && done.value("request_id", "") == pair.first &&
              !done.contains("stats"), "R5 baseline: completed with no cache statistics");
    }

    // A 4-token prompt (tokens 1,2,3,4) with max_new=2: prefill must get exactly the first 3 tokens
    // (n - 1), and the first delta must be token 4 + 1 = 5 (the last prompt position's prediction), per
    // the split documented in stage_worker.hpp's gen-handling.
    // max_new is 5, not 2: the busy-rejection check below needs a real wall-clock window (several more
    // 20ms positions) between req-A's first delta and its done for gen2's bytes to reliably reach
    // `incoming` before req-A's slot frees up - with too few positions this is a genuine, found-not-assumed
    // race (see that check's comment).
    json gen1;
    gen1["type"] = "gen"; gen1["request_id"] = "req-A"; gen1["tokens"] = {1, 2, 3, 4}; gen1["max_new"] = 5;
    send_json(data_conn, gen1);

    json delta1 = recv_json();
    check(delta1.value("type", "") == "delta" && delta1.value("request_id", "") == "req-A" &&
         delta1.value("token", -1) == 5,
         "B: first delta is token 5 (last prompt token 4, + 1)");

    // Sent now, while req-A is still mid-flight (one more position still to go before max_new=2), with
    // `cfg.batch` left at its default of 1 - so there is no free slot for req-B yet. Earlier (Tier 1) this
    // would have sat unread in the TCP buffer until req-A finished, because the loop only read the socket
    // once its self-feed chain (`pending`) was empty - a `gen` sent while busy was queued, never actually
    // rejected. The ADR 0005 addendum's opportunistic incoming-check (every iteration, before draining
    // `pending`) fixes exactly this: a `gen` over capacity now gets a LIVE `error{code:batch_full}` before
    // req-A's slot is freed - but EXACTLY where that error lands relative to req-A's own remaining delta is
    // a genuine race (whether the reader thread has drained gen2's bytes into `incoming` by the time the
    // main loop checks it, vs. req-A's already-queued `pending` continuation) - so this collects messages
    // until req-A's `done` instead of asserting one fixed order.
    json gen2;
    gen2["type"] = "gen"; gen2["request_id"] = "req-B"; gen2["tokens"] = {9}; gen2["max_new"] = 1;
    send_json(data_conn, gen2);

    const auto done_tokens_check = [&](const json& done, const char* expect_id, std::vector<int> expect) {
        check(done.value("type", "") == "done" && done.value("request_id", "") == expect_id,
             std::string("B: done for ") + expect_id);
        const auto got = done.value("tokens", std::vector<int>{});
        check(got == expect, std::string("B: ") + expect_id + " done.tokens matches");
    };

    int req_a_deltas = 0;
    bool saw_busy = false;
    json done1;
    for (;;) {
        json msg = recv_json();
        const std::string type = msg.value("type", "");
        if (type == "delta" && msg.value("request_id", "") == "req-A") { ++req_a_deltas; continue; }
        if (type == "error" && msg.value("code", "") == "batch_full") { saw_busy = true; continue; }
        if (type == "done") { done1 = msg; break; }
        check(false, "B: unexpected message while waiting for req-A's done: " + msg.dump());
        break;
    }
    check(req_a_deltas == 4, "B: saw req-A's remaining 4 deltas (tokens 6,7,8,9) before its done");
    check(saw_busy, "B: saw req-B's LIVE error{code:batch_full} before req-A's slot freed - not queued");
    done_tokens_check(done1, "req-A", {5, 6, 7, 8, 9});

    // Now that req-A is finished and its slot is free, a RETRY of the same request is admitted normally.
    json gen2_retry;
    gen2_retry["type"] = "gen"; gen2_retry["request_id"] = "req-B"; gen2_retry["tokens"] = {9};
    gen2_retry["max_new"] = 1;
    send_json(data_conn, gen2_retry);
    json delta_b = recv_json();
    check(delta_b.value("type", "") == "delta" && delta_b.value("request_id", "") == "req-B" &&
         delta_b.value("token", -1) == 10,
         "B: req-B retried after req-A freed the slot -> admitted, delta 10");
    json done_b = recv_json();
    done_tokens_check(done_b, "req-B", {10});

    // Now that req-A and req-B are both finished, a new request is admitted normally.
    json gen3;
    // max_new is generous on purpose: at 20ms/position (see compute()'s comment), this gives the
    // cancellation below a wide, non-racy window to land well before the request would finish naturally.
    gen3["type"] = "gen"; gen3["request_id"] = "req-C"; gen3["tokens"] = {7}; gen3["max_new"] = 40;
    send_json(data_conn, gen3);
    json delta3 = recv_json();
    check(delta3.value("type", "") == "delta" && delta3.value("request_id", "") == "req-C" &&
         delta3.value("token", -1) == 8,
         "B: one-token prompt req-C -> first delta is token 8");

    // Cancel req-C mid-flight via the signal connection. The main loop only checks cancellation between
    // positions (see stage_worker.hpp's comment), so this races the self-feeding decode loop - compute()'s
    // 20ms/position cost and req-C's generous max_new (see gen3's comment) are what make this race safe to
    // call non-flaky rather than a true guarantee.
    json cancel;
    cancel["type"] = "cancel"; cancel["request_id"] = "req-C";
    send_json(signal_conn, cancel);
    // The cancel races whatever position is already in flight, so zero or more further `delta`s for req-C
    // may still arrive before it lands - that is expected, not a bug, and this drains them rather than
    // asserting the very next message is the cancellation.
    json msg;
    int drained = 0;
    for (;;) {
        msg = recv_json();
        if (msg.value("type", "") != "delta") break;
        ++drained;
        if (drained > 40) { check(false, "B: cancel never landed within max_new positions"); break; }
    }
    check(msg.value("type", "") == "error" && msg.value("code", "") == "cancelled" &&
         msg.value("request_id", "") == "req-C",
         "B: req-C cancelled -> error{code:cancelled, request_id:req-C} (after draining " +
             std::to_string(drained) + " in-flight delta(s))");

    json sd; sd["type"] = "shutdown"; sd["deadline_ms"] = 2000;
    send_json(signal_conn, sd);
    worker.join();
    check(worker_err.empty(), "B: stage_worker_run returned cleanly: " + worker_err);
    check(prefill_calls.size() >= 3 && prefill_calls[2] == "1,2,3,", "B: prefill() got exactly the first n-1 tokens");
    const std::vector<std::string> expected = {
        "reset", "prefill@0:21,22,23,", "compute@3:24",
        "reset", "prefill@0:21,22,23,24,25,", "compute@5:26",
    };
    for (size_t i = 0; i < std::min(trace.size(), expected.size()); ++i)
        std::fprintf(stderr, "  R5 baseline %zu: %s\n", i, trace[i].c_str());
    check(trace.size() >= expected.size() && std::equal(expected.begin(), expected.end(), trace.begin()),
          "R5 baseline: the next gen for the same session calls reset and prefills from position zero");
}

// ---- Section C: EntryBridge::admit's capacity limit, in isolation -----------------------------------

void section_c() {
    std::fprintf(stderr, "[section C: EntryBridge admission capacity, no socket]\n");
    EntryBridge bridge;
    uint64_t id1 = 0, id2 = 0;
    check(bridge.admit("req-X", 10, /*max_in_flight=*/1, /*session_id=*/0, id1), "C: first admit succeeds (capacity 1)");
    check(bridge.in_flight() == 1, "C: in_flight() == 1 after one admit");
    uint64_t id2_attempt = 0;
    check(!bridge.admit("req-Y", 10, /*max_in_flight=*/1, /*session_id=*/0, id2_attempt),
         "C: second admit at capacity 1 is refused");
    check(bridge.in_flight() == 1, "C: in_flight() still 1 after the refused admit");
    bridge.release(id1);
    check(bridge.in_flight() == 0, "C: in_flight() == 0 after release");
    check(bridge.admit("req-Y", 10, /*max_in_flight=*/1, /*session_id=*/0, id2), "C: admit succeeds again after release");
    check(id2 != id1, "C: a released wire id is not reused for a different request");
    std::string resolved;
    check(bridge.resolve(id2, resolved) && resolved == "req-Y", "C: resolve() finds the newly admitted request");
    check(!bridge.resolve(id1, resolved), "C: resolve() correctly fails for a released id");

    // Capacity above 1 - section B leaves cfg.batch at its default of 1; a bridge is always given
    // whatever `batch` the caller configures (see stage_worker.hpp's admit() call site), so this proves
    // the limit is the CALLER's choice, not baked into EntryBridge.
    EntryBridge bridge2;
    uint64_t a = 0, b = 0, c3 = 0;
    check(bridge2.admit("p", 5, /*max_in_flight=*/2, /*session_id=*/0, a), "C: capacity 2, first admit ok");
    check(bridge2.admit("q", 5, /*max_in_flight=*/2, /*session_id=*/0, b), "C: capacity 2, second admit ok");
    check(!bridge2.admit("r", 5, /*max_in_flight=*/2, /*session_id=*/0, c3), "C: capacity 2, third admit refused");
}

// ---- Section D: a real two-stage chain, timing-based proof of actual overlap ------------------------
//
// Two real stage_worker_run instances (stage A, layers [0,1); stage B, layers [1,2)), each with 2
// resident slots. Two driver threads (one per request) each run their own request through BOTH stages,
// round-trip after round-trip, inserting an artificial "transit" sleep between stages to stand in for a
// real inter-machine hop. Because TWO driver threads write to and read from the SAME two connections
// concurrently, and stage_worker_run does not promise to reply in send order once more than one request_id
// is in flight (that is the whole point of wire v4), a connection needs its own demultiplexer on this
// (test/daemon) side too - the same problem stage_worker.hpp solves for a real daemon, solved here in
// miniature so the test itself does not introduce a race that looks like a production bug.

using Clock = std::chrono::steady_clock;

// Reads frames off one connection in its own thread and routes them (by request_id) to whichever caller
// is blocked in recv_for() waiting for that request's next frame. Without this, two driver threads
// reading the same connection directly could each accidentally consume the OTHER's reply.
class FrameDemux {
public:
    explicit FrameDemux(BoundarySocket& conn) : conn_(conn) {
        reader_ = std::thread([this] { run(); });
    }
    ~FrameDemux() { if (reader_.joinable()) reader_.join(); }

    bool send(const BoundaryFrame& f) {
        std::lock_guard<std::mutex> lock(send_mu_);
        std::vector<uint8_t> bytes;
        std::string err;
        if (!boundary_serialize(f, bytes, err)) return false;
        return conn_.send_frame(bytes, err);
    }

    BoundaryFrame recv_for(uint64_t request_id) {
        std::unique_lock<std::mutex> lock(mu_);
        cv_.wait(lock, [&] { return !queues_[request_id].empty() || done_; });
        BoundaryFrame f = std::move(queues_[request_id].front());
        queues_[request_id].pop_front();
        return f;
    }

private:
    void run() {
        for (;;) {
            std::vector<uint8_t> bytes;
            std::string err;
            if (!conn_.recv_frame(bytes, err, 1 << 20)) {
                std::lock_guard<std::mutex> lock(mu_);
                done_ = true;
                cv_.notify_all();
                return;
            }
            BoundaryFrame f;
            if (!boundary_deserialize(bytes.data(), bytes.size(), f, err)) {
                std::lock_guard<std::mutex> lock(mu_);
                done_ = true;
                cv_.notify_all();
                return;
            }
            std::lock_guard<std::mutex> lock(mu_);
            queues_[f.request_id].push_back(std::move(f));
            cv_.notify_all();
        }
    }

    BoundarySocket& conn_;
    std::mutex mu_, send_mu_;
    std::condition_variable cv_;
    std::unordered_map<uint64_t, std::deque<BoundaryFrame>> queues_;
    bool done_ = false;
    std::thread reader_;
};

void section_d() {
    std::fprintf(stderr, "[section D: real two-stage chain, timing-based overlap proof]\n");

    BoundarySocket a_data_l, a_signal_l, b_data_l, b_signal_l;
    int a_data_p = 0, a_signal_p = 0, b_data_p = 0, b_signal_p = 0;
    std::string err;
    check(a_data_l.listen_on(0, a_data_p, err), "D: stage A data listener bound");
    check(a_signal_l.listen_on(0, a_signal_p, err), "D: stage A signal listener bound");
    check(b_data_l.listen_on(0, b_data_p, err), "D: stage B data listener bound");
    check(b_signal_l.listen_on(0, b_signal_p, err), "D: stage B signal listener bound");

    StageWorkerConfig cfg_a, cfg_b;
    cfg_a.worker_data_port = a_data_p;
    cfg_a.worker_signal_port = a_signal_p;
    cfg_a.instance_id = "stage-a"; cfg_a.lo = 0; cfg_a.hi = 1; cfg_a.batch = 2;
    cfg_b.worker_data_port = b_data_p;
    cfg_b.worker_signal_port = b_signal_p;
    cfg_b.instance_id = "stage-b"; cfg_b.lo = 1; cfg_b.hi = 2; cfg_b.batch = 2;

    struct Interval { std::string label; Clock::time_point start, end; };
    std::mutex log_mu;
    std::vector<Interval> compute_log;   // tagged by request label, not which stage - see make_compute

    // Identifies which logical request a position belongs to by the TOKEN VALUE's range, not request_id:
    // stage A's compute callback gets `input == nullptr` for lo == 0 (StageWorkerCompute's own comment),
    // so there is nothing to read a request_id off of inside compute() itself. Request 1's tokens stay in
    // [1000, 2000); request 2's in [2000, 3000) - both stages just do token + 1, so the range survives
    // every hop, which is enough to label a compute event without threading request_id through the
    // callback signature just for this test.
    auto label_for = [](int32_t token) { return token < 2000 ? std::string("R1") : std::string("R2"); };
    auto make_compute = [&](int compute_ms) {
        return [&log_mu, &compute_log, compute_ms, label_for](int, const BoundaryFrame*, int32_t token, int64_t,
                                                               BoundaryFrame& out, std::string&) {
            const auto t0 = Clock::now();
            std::this_thread::sleep_for(std::chrono::milliseconds(compute_ms));
            const auto t1 = Clock::now();
            out.next_token.assign(1, token + 1);
            out.n_tensors = 0;
            std::lock_guard<std::mutex> lock(log_mu);
            compute_log.push_back({label_for(token), t0, t1});
            return true;
        };
    };
    StageWorkerCompute compute_a = make_compute(5);
    StageWorkerCompute compute_b = make_compute(5);
    StageWorkerReset reset = [](int, std::string&) { return true; };
    StageWorkerPrefill prefill = nullptr;

    std::string err_a, err_b;
    StageWorkerStats stats_a, stats_b;
    std::thread worker_a([&] { stage_worker_run(cfg_a, compute_a, reset, prefill, &stats_a, err_a); });
    std::thread worker_b([&] { stage_worker_run(cfg_b, compute_b, reset, prefill, &stats_b, err_b); });

    BoundarySocket a_data, a_signal, b_data, b_signal;
    check(a_data_l.accept_one(a_data, err), "D: stage A data accepted");
    check(daemon_hello(a_data, "stage-a", 0, 1), "D: stage A data hello");
    check(a_signal_l.accept_one(a_signal, err), "D: stage A signal accepted");
    check(daemon_hello(a_signal, "stage-a", 0, 1), "D: stage A signal hello");
    check(daemon_recv_ready(a_data), "D: stage A ready");
    check(b_data_l.accept_one(b_data, err), "D: stage B data accepted");
    check(daemon_hello(b_data, "stage-b", 1, 2), "D: stage B data hello");
    check(b_signal_l.accept_one(b_signal, err), "D: stage B signal accepted");
    check(daemon_hello(b_signal, "stage-b", 1, 2), "D: stage B signal hello");
    check(daemon_recv_ready(b_data), "D: stage B ready");

    FrameDemux a_demux(a_data), b_demux(b_data);

    struct TransitLog { std::string label; Clock::time_point start, end; };
    std::mutex transit_mu;
    std::vector<TransitLog> transit_log;

    const int kPositions = 4;
    const int kTransitMs = 40;   // >> compute_ms (5): the window the overlap proof below needs to be real

    // One full round trip per position: stage A, an artificial A->B transit delay, stage B, an artificial
    // B->A transit delay (closing the ring back to the head) - see boundary_wire.hpp's header comment on
    // why a single request's own path is a cycle back to its entry stage.
    auto drive = [&](const std::string& label, uint64_t request_id, int32_t start_token) {
        int32_t token = start_token;
        for (int i = 0; i < kPositions; ++i) {
            BoundaryFrame in_a;
            in_a.kind = kBoundaryRows;
            in_a.request_id = request_id;
            in_a.pos0 = (int64_t) i;
            in_a.rows = 1;
            in_a.next_token = {token};
            a_demux.send(in_a);
            BoundaryFrame out_a = a_demux.recv_for(request_id);

            const auto t0 = Clock::now();
            std::this_thread::sleep_for(std::chrono::milliseconds(kTransitMs));
            const auto t1 = Clock::now();
            { std::lock_guard<std::mutex> lock(transit_mu); transit_log.push_back({label, t0, t1}); }

            BoundaryFrame in_b = out_a;
            in_b.request_id = request_id;
            b_demux.send(in_b);
            BoundaryFrame out_b = b_demux.recv_for(request_id);

            const auto t2 = Clock::now();
            std::this_thread::sleep_for(std::chrono::milliseconds(kTransitMs));
            const auto t3 = Clock::now();
            { std::lock_guard<std::mutex> lock(transit_mu); transit_log.push_back({label, t2, t3}); }

            token = out_b.next_token.empty() ? -1 : out_b.next_token[0];
        }
    };

    std::thread d1([&] { drive("R1", 1, 1000); });
    std::thread d2([&] { drive("R2", 2, 2000); });
    d1.join();
    d2.join();

    // THE PROOF: a transit interval belonging to one request overlapping, in REAL wall-clock time, with a
    // compute interval belonging to the OTHER request - not "both eventually finished", but a stage
    // genuinely computing request Y's position during a window where request Z's frame was away in
    // (simulated) transit, not at that stage at all.
    auto overlaps = [](Clock::time_point a0, Clock::time_point a1, Clock::time_point b0, Clock::time_point b1) {
        return a0 < b1 && b0 < a1;
    };
    int overlap_count = 0;
    for (const auto& t : transit_log) {
        for (const auto& c : compute_log) {
            if (c.label == t.label) continue;   // must be the OTHER request
            if (overlaps(t.start, t.end, c.start, c.end)) ++overlap_count;
        }
    }
    std::fprintf(stderr,
                "  (section D: %d compute/transit overlaps found across %zu transit windows and %zu "
                "compute events)\n",
                overlap_count, transit_log.size(), compute_log.size());
    check(overlap_count > 0,
         "D: found a real wall-clock overlap - a stage computed one request's position WHILE the other "
         "request's frame was in (simulated) transit elsewhere, not merely interleaved after the fact");

    // Correctness, not just timing: both requests were admitted exactly once per stage despite running
    // concurrently through two real driver threads, not one thread sending frames back-to-back.
    check(stats_a.requests == 2 && stats_b.requests == 2, "D: both stages saw both requests exactly once");

    auto send_end = [&](uint64_t request_id) {
        BoundaryFrame end_f;
        end_f.kind = kBoundaryEnd;
        end_f.request_id = request_id;
        end_f.rows = 1;
        a_demux.send(end_f);
        b_demux.send(end_f);
    };
    send_end(1);
    send_end(2);

    auto send_shutdown = [&](BoundarySocket& signal_conn) {
        json sd; sd["type"] = "shutdown"; sd["deadline_ms"] = 2000;
        const std::string text = sd.dump();
        std::vector<uint8_t> bytes(text.begin(), text.end());
        std::string serr;
        signal_conn.send_frame(bytes, serr);
    };
    send_shutdown(a_signal);
    send_shutdown(b_signal);
    worker_a.join();
    worker_b.join();
    check(err_a.empty(), "D: stage A stage_worker_run returned cleanly: " + err_a);
    check(err_b.empty(), "D: stage B stage_worker_run returned cleanly: " + err_b);
}

// ---- Section E: GenFields.session_id round-trips over the real wire (Tectonic ADR 0007 §4) ----------
//
// Sections A-D predate session_id and never set it, so none of them would notice a wrong JSON key
// (e.g. a typo like "sesion_id") silently zeroing every session's routing key on the wire - this is the
// one new thing control_wire.cpp actually serializes for this change, as opposed to stage_worker.hpp's
// edits, which are one-line copies next to an already-proven request_id line each. Real sockets, not a
// struct-to-struct comparison, so a framing-level mistake (wrong byte order, wrong field width) would
// show here too, not just a JSON round-trip through the same process.
void section_e() {
    std::fprintf(stderr, "[section E: GenFields.session_id round-trips over the wire]\n");

    BoundarySocket listener;
    int port = 0;
    std::string err;
    check(listener.listen_on(0, port, err), "E: listener bound");

    BoundarySocket server_side;
    std::thread acceptor([&] { check(listener.accept_one(server_side, err), "E: server accepted"); });
    BoundarySocket client_side;
    check(client_side.connect_to("127.0.0.1", port, 5000, err), "E: client connected");
    acceptor.join();

    GenFields sent;
    sent.request_id = "sess-req-1";
    sent.tokens = {1, 2, 3};
    sent.max_new = 4;
    sent.session_id = 0xDEADBEEFCAFEULL;
    sent.frontend_instance_id = "frontend-verified-1";
    check(control_send_gen(client_side, sent, err), "E: control_send_gen: " + err);

    GenFields got;
    std::string type;
    check(control_recv_gen(server_side, got, type, err), "E: control_recv_gen: " + err);
    check(type == "gen", "E: type is gen");
    check(got.request_id == sent.request_id, "E: request_id round-trips");
    check(got.frontend_instance_id == sent.frontend_instance_id, "E: frontend identity round-trips");
    check(got.session_id == sent.session_id,
         "E: session_id round-trips (" + std::to_string(got.session_id) + " vs " +
             std::to_string(sent.session_id) + ")");

    // The legal-zero case (ADR 0007: "0 仍然合法，不是协议级必须非零") must not be confused with "absent".
    GenFields zero_sent;
    zero_sent.request_id = "sess-req-2";
    zero_sent.tokens = {1};
    zero_sent.max_new = 1;
    zero_sent.session_id = 0;
    check(control_send_gen(client_side, zero_sent, err), "E: control_send_gen (session_id 0): " + err);
    GenFields zero_got;
    check(control_recv_gen(server_side, zero_got, type, err), "E: control_recv_gen (session_id 0): " + err);
    check(zero_got.session_id == 0, "E: session_id 0 round-trips as 0, not some other default");
    check(zero_got.frontend_instance_id.empty(), "E: raw token request has no frontend identity");

    const PromptTokenStats cold{0, 3};
    check(control_send_done(server_side, sent.request_id, {4}, err, &cold), "E: sends measured zero reuse");
    std::vector<uint8_t> bytes;
    check(client_side.recv_frame(bytes, err, 1 << 20), "E: receives measured done");
    const json done = json::parse(bytes.begin(), bytes.end());
    check(done.at("stats") == json{{"reused_tokens", 0}, {"computed_tokens", 3}},
          "E: reported zero is present on the wire");
    check(control_send_done(server_side, zero_sent.request_id, {2}, err), "E: sends done without metrics");
    check(client_side.recv_frame(bytes, err, 1 << 20), "E: receives unmeasured done");
    check(!json::parse(bytes.begin(), bytes.end()).contains("stats"), "E: unmeasured done omits stats");
}

// ---- Section F: a cancel is resolved by the id it NAMES, not by whatever is current ---------------
//
// The signal thread's kCancel branch used to mark current_request_id's slot on the reasoning that an
// interior stage cannot turn a Tectonic-level string id into this process's wire id. That reasoning is
// false at entry, which owns the bridge holding exactly that mapping - and the failure mode is not a
// missed cancel but a LEAKED one: the named request's slot is never marked, drain_cancelled_slots never
// closes it, its bridge entry is never released, and at --batch 1 every later request is refused with
// batch_full while the daemon's own counters read empty (measured 2026-11-29 on real hardware).
//
// Section C already covers resolve()'s forward direction. What it does not cover - and what this section
// exists for - is resolve_reverse(), the mapping the fix depends on. Two admits, so "the request the
// cancel names" and "the request admitted last" are genuinely different requests: a lookup that ignored
// its argument (or scanned for the most recent entry) would still pass a single-request test.
void section_f() {
    std::fprintf(stderr, "[section F: a cancel resolves by the id it names, not by the newest entry]\n");
    EntryBridge bridge;
    uint64_t first = 0, second = 0;
    // Capacity 2 on purpose: the whole point of the bug is that a cancel arrives while ANOTHER request
    // is the current one, which at capacity 1 could not happen.
    check(bridge.admit("cancel-me", 10, /*max_in_flight=*/2, /*session_id=*/0, first),
         "F: first admit succeeds");
    check(bridge.admit("still-running", 10, /*max_in_flight=*/2, /*session_id=*/0, second),
         "F: second admit succeeds");
    check(first != second, "F: the two requests got distinct wire ids");

    // The fix's core: naming the OLDER request must return the OLDER wire id, not the newest.
    uint64_t got = 0;
    check(bridge.resolve_reverse("cancel-me", got) && got == first,
         "F: resolve_reverse names the older request's own wire id, not the newest entry");
    check(bridge.resolve_reverse("still-running", got) && got == second,
         "F: resolve_reverse distinguishes the newer request too");

    // An id that was never admitted must not resolve to anything - falling back to a wrong wire id here
    // is exactly the bug (it would mark an innocent request's slot cancelled).
    check(!bridge.resolve_reverse("never-admitted", got),
         "F: resolve_reverse fails for an id that was never admitted");
    check(!bridge.resolve_reverse("", got), "F: resolve_reverse fails for the empty id");

    // And the consequence the fix is FOR: releasing by what the cancel resolved frees that request's
    // entry, leaving the other one admitted. This is the state the leak prevented.
    bridge.release(first);
    check(bridge.in_flight() == 1, "F: releasing the cancelled request leaves the other one admitted");
    std::string name;
    check(!bridge.resolve(first, name), "F: the cancelled request's entry is gone");
    check(bridge.resolve(second, name) && name == "still-running",
         "F: the still-running request is untouched by the other's cancel");
}

// ---- Section G: stage-0's one-shot decision on the returning frame --------------------------------

void section_g() {
    std::fprintf(stderr, "[section G: prefix recovery release gate]\n");
    using Action = PrefixResumeBarrier::Action;
    const auto now = PrefixResumeBarrier::Clock::time_point{};
    const auto deadline = now + std::chrono::seconds(1);
    BoundaryFrame prepare;
    prepare.kind = kBoundaryPrefixPrepare;
    prepare.request_id = 78;
    prepare.session_id = 42;
    prepare.prefix_origin = "stage-0-current-instance";
    prepare.model_fingerprint = 8;
    prepare.layer_begin = 0;
    prepare.layer_end = 24;
    prepare.pos0 = prepare.rows = 3;
    prepare.next_token = {11, 12, 13};

    BoundaryFrame ready = prepare;
    ready.layer_begin = 24;
    ready.layer_end = 48;
    BoundaryFrame miss = ready;
    miss.kind = kBoundaryPrefixMiss;
    BoundaryFrame reset = ready;
    reset.kind = kBoundaryPrefixReset;
    reset.pos0 = 0;
    reset.rows = 1;
    reset.next_token = {-1};

    PrefixResumeBarrier warm(prepare, 24, 48, deadline);
    check(warm.tick(now) == Action::wait, "G: local preparation alone cannot start suffix work");
    check(warm.returned(prepare, now) == Action::wait, "G: an echo from the head is not a returning tail");
    check(std::string(warm.phase_name()) == "preparing" && std::string(warm.last_decision()) == "producer_mismatch",
          "G: diagnostic identifies an ignored frame without changing the phase");
    auto wrong = ready;
    --wrong.request_id;
    check(warm.returned(wrong, now) == Action::wait, "G: a previous attempt cannot release the gate");
    wrong = ready;
    wrong.prefix_origin = "stage-0-previous-instance";
    check(warm.returned(wrong, now) == Action::wait, "G: same numbered request before restart cannot release the gate");
    check(std::string(warm.last_decision()) == "origin_mismatch", "G: stale instance diagnostic");
    wrong = ready;
    ++wrong.session_id;
    check(warm.returned(wrong, now) == Action::wait, "G: a different session cannot release the gate");
    wrong = ready;
    ++wrong.model_fingerprint;
    check(warm.returned(wrong, now) == Action::wait, "G: a different model cannot release the gate");
    wrong = ready;
    ++wrong.next_token.back();
    check(warm.returned(wrong, now) == Action::wait, "G: identical position is not identical prefix");
    wrong = ready;
    --wrong.pos0;
    check(warm.returned(wrong, now) == Action::wait, "G: prefix at a different position is not a hit");
    check(warm.returned(reset, now) == Action::wait, "G: an unsolicited reset cannot start cold work");
    check(warm.returned(ready, now) == Action::start_suffix, "G: matching tail confirmation releases suffix");
    check(warm.returned(ready, now) == Action::idle, "G: duplicate ready cannot launch a second run");

    PrefixResumeBarrier cold(prepare, 24, 48, deadline);
    check(cold.returned(miss, now) == Action::reset_path, "G: a miss requests a reset, not computation");
    check(std::string(cold.phase_name()) == "resetting" && std::string(cold.last_decision()) == "miss_received",
          "G: missing prefix is separate from a timeout");
    check(cold.tick(now) == Action::wait, "G: cold computation must wait for reset to complete");
    check(cold.returned(ready, now) == Action::wait, "G: a late prepare cannot bypass reset");
    check(cold.returned(miss, now) == Action::wait, "G: a duplicate miss cannot launch a second reset");
    wrong = reset;
    ++wrong.request_id;
    check(cold.returned(wrong, now) == Action::wait, "G: another attempt's reset cannot authorize cold work");
    check(cold.returned(reset, now) == Action::start_cold, "G: verified full reset authorizes cold work");
    check(cold.returned(reset, now) == Action::idle, "G: duplicate reset cannot run twice");

    PrefixResumeBarrier timed_out(prepare, 24, 48, deadline);
    check(timed_out.returned(miss, now) == Action::reset_path, "G: enters reset before deadline");
    check(timed_out.returned(reset, deadline) == Action::fail, "G: reset deadline cannot authorize computation");
    check(std::string(timed_out.last_decision()) == "deadline", "G: timeout diagnostic is not invalid proposal");
    check(timed_out.tick(deadline) == Action::idle, "G: failure is emitted once");
    PrefixResumeBarrier cancelled(prepare, 24, 48, deadline);
    check(cancelled.abort() == Action::fail, "G: cancel fails an unstarted attempt");
    check(cancelled.returned(ready, now) == Action::idle, "G: ready after cancellation cannot dispatch");
    check(cancelled.abort() == Action::idle, "G: duplicate cancel is a no-op");
    --prepare.rows;
    PrefixResumeBarrier invalid(prepare, 24, 48, deadline);
    check(invalid.tick(now) == Action::fail, "G: malformed proposal never authorizes an attempt");
    check(std::string(invalid.last_decision()) == "invalid_proposal", "G: malformed proposal is not deadline expiry");
}

// ---- Section H: downstream preparation over the real worker socket -------------------------------

void section_h() {
    std::fprintf(stderr, "[section H: downstream prefix reservation]\n");
    BoundarySocket data_listener, signal_listener;
    int data_port = 0, signal_port = 0;
    std::string err;
    check(data_listener.listen_on(0, data_port, err), "H: data listener bound");
    check(signal_listener.listen_on(0, signal_port, err), "H: signal listener bound");
    StageWorkerConfig cfg;
    cfg.lo = 24;
    cfg.hi = 48;
    cfg.instance_id = "test-prefix-tail";
    cfg.worker_data_port = data_port;
    cfg.worker_signal_port = signal_port;
    cfg.prefix_lease = std::chrono::milliseconds(500);

    std::atomic<int> computes{0}, restores{0}, resets{0}, suffix_prefills{0};
    std::atomic<int64_t> last_compute_pos{-1};
    std::mutex reset_mu;
    std::condition_variable reset_cv;
    cfg.prefix_restore = [&](int slot, const BoundaryFrame& f, const std::atomic<bool>&) {
        ++restores;
        return slot == 0 && f.pos0 == 3 && f.next_token == std::vector<int32_t>{11, 12, 13};
    };
    StageWorkerCompute compute = [&](int, const BoundaryFrame*, int32_t token, int64_t pos,
                                     BoundaryFrame& out, std::string&) {
        ++computes;
        last_compute_pos = pos;
        out.next_token = {token + 1};
        return true;
    };
    StageWorkerPrefill prefill = [&](int slot, const int32_t* tokens, int64_t n, int64_t pos, const float* hand,
                                     int64_t elems, const std::atomic<bool>*, const StageWorkerEmit&, std::string& reason) {
        if (slot != 0 || !hand || elems != 1 || n != 1 || pos != 3 || tokens[0] != 14 || hand[0] != 14.0f) {
            reason = "unexpected suffix prefill";
            return false;
        }
        ++suffix_prefills;
        return true;
    };
    StageWorkerReset reset = [&](int, std::string&) {
        std::lock_guard<std::mutex> lock(reset_mu);
        ++resets;
        reset_cv.notify_all();
        return true;
    };
    std::string worker_err;
    std::thread worker([&] { stage_worker_run(cfg, compute, reset, prefill, nullptr, worker_err); });
    BoundarySocket data, signal;
    check(data_listener.accept_one(data, err), "H: data accepted");
    check(daemon_hello(data, cfg.instance_id, cfg.lo, cfg.hi), "H: data hello");
    check(signal_listener.accept_one(signal, err), "H: signal accepted");
    check(daemon_hello(signal, cfg.instance_id, cfg.lo, cfg.hi), "H: signal hello");
    check(daemon_recv_ready(data), "H: worker ready");
    check(data.set_timeouts(3000, 3000, err), "H: bounded data I/O");

    auto send = [&](const BoundaryFrame& f) {
        std::vector<uint8_t> bytes;
        std::string reason;
        const bool sent = boundary_serialize(f, bytes, reason) && data.send_frame(bytes, reason);
        check(sent, "H: send frame: " + reason);
    };
    auto expect = [&](const BoundaryFrame& sent, uint16_t kind) {
        std::vector<uint8_t> bytes;
        BoundaryFrame got;
        std::string reason;
        const bool received = data.recv_frame(bytes, reason, 1 << 20) &&
                              boundary_deserialize(bytes.data(), bytes.size(), got, reason);
        check(received, "H: receive response: " + reason);
        check(got.kind == kind && got.request_id == sent.request_id && got.session_id == sent.session_id &&
              got.prefix_origin == sent.prefix_origin && got.layer_begin == 24 && got.layer_end == 48,
              "H: response comes from tail for the same attempt");
    };
    auto make_reset = [](BoundaryFrame f) {
        f.kind = kBoundaryPrefixReset;
        f.pos0 = 0;
        f.rows = 1;
        f.next_token = {-1};
        return f;
    };
    BoundaryFrame prepare;
    prepare.kind = kBoundaryPrefixPrepare;
    prepare.prefix_origin = "head-this-boot";
    prepare.request_id = 1;
    prepare.session_id = 82;
    prepare.model_fingerprint = 782;
    prepare.layer_end = 24;
    prepare.pos0 = prepare.rows = 3;
    prepare.next_token = {11, 12, 13};
    send(prepare);
    expect(prepare, kBoundaryPrefixPrepare);

    const std::string unrelated_cancel = R"({"type":"cancel","request_id":"a-different-request"})";
    check(signal.set_timeouts(3000, 3000, err), "H: bounded signal I/O");
    check(signal.send_frame({unrelated_cancel.begin(), unrelated_cancel.end()}, err), "H: sends unrelated cancel");
    std::vector<uint8_t> ack_bytes;
    const bool received_ack = signal.recv_frame(ack_bytes, err, 1 << 20);
    check(received_ack, "H: receives unrelated cancel acknowledgement");
    if (received_ack) {
        const auto ack = json::parse(ack_bytes.begin(), ack_bytes.end());
        check(ack.value("type", "") == "cancel_ack" && ack.value("status", "") == "unknown",
              "H: a prepared slot does not guess which request to cancel");
    }

    auto discard = make_reset(prepare);
    auto stale = discard;
    stale.prefix_origin = "head-previous-boot";
    send(stale);
    BoundaryFrame early;
    early.kind = kBoundaryRows;
    early.request_id = prepare.request_id;
    early.session_id = prepare.session_id;
    early.layer_end = 24;
    early.pos0 = 0; // would otherwise reset and start computing
    early.rows = 1;
    early.next_token = {11};
    send(early);
    send(discard);
    expect(discard, kBoundaryPrefixReset);
    check(resets == 1 && computes == 0, "H: stale reset and early data did not undo the reservation");

    const auto retired = prepare;
    send(retired); // must not reopen an already retired attempt
    ++prepare.request_id;
    prepare.next_token[2] = 33;
    send(prepare);
    expect(prepare, kBoundaryPrefixMiss);
    discard = make_reset(prepare);
    send(discard);
    expect(discard, kBoundaryPrefixReset);
    check(restores == 2 && resets == 2 && computes == 0, "H: miss reserves until a complete reset");

    ++prepare.request_id;
    prepare.next_token[2] = 13;
    send(prepare);
    expect(prepare, kBoundaryPrefixPrepare);
    {
        std::unique_lock<std::mutex> lock(reset_mu);
        check(reset_cv.wait_for(lock, std::chrono::seconds(3), [&] { return resets >= 3; }),
              "H: a lost response lease expires and resets the downstream slot");
    }
    early.request_id = 4;
    send(early);
    expect(early, kBoundaryRows);
    check(resets == 4 && computes == 1, "H: cold work is possible after the expired slot was cleaned");
    auto done = early;
    done.kind = kBoundaryEnd;
    send(done);

    prepare.request_id = 5;
    send(prepare);
    expect(prepare, kBoundaryPrefixPrepare);
    auto start = prepare;
    start.kind = kBoundaryPrefixStart;
    auto stale_start = start;
    stale_start.prefix_origin = "head-previous-boot";
    send(stale_start);
    early.request_id = prepare.request_id;
    early.pos0 = 3;
    send(early); // correct position, but no matching Start yet
    send(start);
    early.pos0 = 0;
    send(early); // wrong absolute position even after Start

    BoundaryFrame suffix = early;
    suffix.kind = kBoundaryRequest;
    suffix.pos0 = 3;
    suffix.next_token = {14};
    send(suffix);
    BoundaryFrame chunk = suffix;
    chunk.kind = kBoundaryPrompt;
    check(boundary_frame_alloc(chunk, 1, {"R"}, {1}), "H: allocated a single-row suffix");
    chunk.storage[0] = 14.0f;
    send(chunk);
    early.pos0 = 4;
    early.next_token = {15};
    send(early);
    expect(early, kBoundaryRows);
    check(suffix_prefills == 1 && last_compute_pos == 4 && computes == 2 && resets == 4,
          "H: start uses the restored slot, exact suffix position, and no reset");
    done.request_id = early.request_id;
    send(done);

    const std::string shutdown = R"({"type":"shutdown","deadline_ms":2000})";
    check(signal.send_frame({shutdown.begin(), shutdown.end()}, err), "H: shutdown sent");
    worker.join();
    check(worker_err.empty(), "H: worker returned cleanly: " + worker_err);
}

// ---- Section I: a mid-prefill cancellation tombstones even without prefix_capture ------------------

// Tectonic: stage_worker.hpp's whole-prompt branch only called remember_cancelled() inside the
// prefix_capture+entry_bridge arm, then unconditionally forgot it again whenever prefix_capture was
// unset - the common case, with no entry_bridge at all in this test. The engine's own internal
// chunking (StageWorkerPrefill's doc comment: "the engine checks [cancelled] between prompt chunks")
// can already have emit()'d a later position before noticing the cancel flag and returning early, so a
// real deployment can have that later position loop back as an ordinary decode continuation after the
// slot is gone - landing on exactly the "no slot and no tombstone: genuinely never started" fatal path
// the 2026-11-29 fix (kCancelledTombstones) exists to avoid, just reached from prefill instead of from
// idle-drain. This section reproduces that: a fake prefill() emits one chunk, then reports cancelled;
// a stale decode continuation for the same request_id follows. Before the fix this kills the worker
// (stage_worker_run returns false); after it, the stale frame is dropped and the worker keeps serving.
void section_i() {
    std::fprintf(stderr, "[section I: prefill cancellation tombstones without prefix_capture]\n");

    BoundarySocket data_listener, signal_listener;
    int data_port = 0, signal_port = 0;
    std::string err;
    check(data_listener.listen_on(0, data_port, err), "I: data listener bound");
    check(signal_listener.listen_on(0, signal_port, err), "I: signal listener bound");

    StageWorkerConfig cfg;
    cfg.worker_data_port = data_port;
    cfg.worker_signal_port = signal_port;
    cfg.instance_id = "test-i";
    cfg.lo = 0;
    cfg.hi = 1;
    cfg.batch = 1;
    // Deliberately unset: this is the common (non-speculative) deployment shape, and the one the old
    // `if (!c.prefix_capture) forget_cancelled(...)` targeted.
    cfg.prefix_capture = nullptr;
    cfg.entry_bridge = nullptr;

    StageWorkerCompute compute = [](int, const BoundaryFrame*, int32_t token, int64_t, BoundaryFrame& out,
                                    std::string&) {
        out.next_token.assign(1, token + 1);
        out.n_tensors = 0;
        return true;
    };
    StageWorkerReset reset = [](int, std::string&) { return true; };
    // Simulates the engine's own internal prompt chunking: emits one chunk for a later position - as if
    // already handed to the next stage (or, single-stage, already looped back toward decode) - and only
    // then notices the cancel flag, matching StageWorkerPrefill's documented "checks it between prompt
    // chunks" behaviour.
    StageWorkerPrefill prefill = [](int, const int32_t*, int64_t, int64_t pos0, const float*, int64_t,
                                    const std::atomic<bool>*, const StageWorkerEmit& emit,
                                    std::string& fail_err) {
        BoundaryFrame chunk;
        chunk.kind = kBoundaryPrompt;
        chunk.pos0 = pos0;
        chunk.rows = 1;
        chunk.next_token = {1};
        if (!emit(chunk)) return false;
        // Unconditional, not a read of *cancelled: the behaviour under test is what stage_worker_run's
        // caller does with an err=="cancelled" return after a chunk has already reached the wire, which
        // is exactly what happens once the real engine's own periodic check (between prompt chunks,
        // per StageWorkerPrefill's doc comment) reads the flag true.
        fail_err = "cancelled";
        return false;
    };

    std::string worker_err;
    StageWorkerStats stats;
    std::thread worker([&] {
        stage_worker_run(cfg, compute, reset, prefill, &stats, worker_err);
    });

    BoundarySocket data_conn, signal_conn;
    check(data_listener.accept_one(data_conn, err), "I: data connection accepted");
    check(daemon_hello(data_conn, "test-i", 0, 1), "I: data hello");
    check(signal_listener.accept_one(signal_conn, err), "I: signal connection accepted");
    check(daemon_hello(signal_conn, "test-i", 0, 1), "I: signal hello");
    check(daemon_recv_ready(data_conn), "I: ready");

    auto send_frame = [&](BoundaryFrame f) {
        std::vector<uint8_t> bytes;
        std::string serr;
        if (!boundary_serialize(f, bytes, serr)) { check(false, "I: serialize: " + serr); return; }
        if (!data_conn.send_frame(bytes, serr)) check(false, "I: send: " + serr);
    };
    auto recv_frame = [&]() -> BoundaryFrame {
        std::vector<uint8_t> bytes;
        std::string rerr;
        BoundaryFrame f;
        if (!data_conn.recv_frame(bytes, rerr, 1 << 20)) { check(false, "I: recv: " + rerr); return f; }
        if (!boundary_deserialize(bytes.data(), bytes.size(), f, rerr)) check(false, "I: deserialize: " + rerr);
        return f;
    };

    // A whole-prompt request (rows > 1 takes the prefill branch regardless of prefix_head/prefix_capture).
    BoundaryFrame prompt;
    prompt.kind = kBoundaryPrompt;
    prompt.request_id = 777;
    prompt.pos0 = 0;
    prompt.rows = 5;
    prompt.next_token = {1, 2, 3, 4, 5};
    send_frame(prompt);

    // The chunk the fake prefill() emitted before it saw the cancel flag.
    BoundaryFrame emitted = recv_frame();
    check(emitted.kind == kBoundaryPrompt && emitted.request_id == 777,
          "I: prefill's own chunk reached the wire before cancellation was noticed");

    // The stale continuation: in a real deployment this is the position the emitted chunk above would
    // eventually cause to loop back. Sent directly here since this test has no real downstream to do
    // the looping - the fix under test is what stage_worker_run does when it arrives.
    BoundaryFrame stale;
    stale.kind = kBoundaryRows;
    stale.request_id = 777;
    stale.pos0 = 3;
    stale.rows = 1;
    stale.next_token = {4};
    send_frame(stale);

    // A second, unrelated request proves the worker is still alive and serving, not wedged behind a
    // return-false it should not have taken.
    BoundaryFrame fresh;
    fresh.kind = kBoundaryRows;
    fresh.request_id = 900;
    fresh.pos0 = 0;
    fresh.rows = 1;
    fresh.next_token = {10};
    send_frame(fresh);
    BoundaryFrame out = recv_frame();
    check(out.request_id == 900 && out.next_token[0] == 11,
          "I: the worker served a fresh request after dropping the stale continuation, not crashed");

    {
        json sd; sd["type"] = "shutdown"; sd["deadline_ms"] = 2000;
        const std::string text = sd.dump();
        std::vector<uint8_t> bytes(text.begin(), text.end());
        std::string serr;
        signal_conn.send_frame(bytes, serr);
    }
    worker.join();
    check(worker_err.empty(), "I: stage_worker_run returned cleanly: " + worker_err);
}

// ---- Section J: per-request GenFields sampling does not cross slots -----------------------------------

void section_j() {
    std::fprintf(stderr, "[section J: per-request GenFields sampling does not cross slots]\n");

    BoundarySocket data_listener, signal_listener;
    int data_port = 0, signal_port = 0;
    std::string err;
    check(data_listener.listen_on(0, data_port, err), "J: data listener bound");
    check(signal_listener.listen_on(0, signal_port, err), "J: signal listener bound");

    EntryBridge bridge;
    StageWorkerConfig cfg;
    cfg.worker_data_port = data_port;
    cfg.worker_signal_port = signal_port;
    cfg.instance_id = "test-j";
    cfg.lo = 0;
    cfg.hi = 1;
    cfg.batch = 2;   // two concurrent admits need two resident slots, not the default one
    cfg.entry_bridge = &bridge;

    // 20ms/position, same as section B's compute() and for the same reason (its own comment): with no
    // delay at all, req-cold's single position can finish and free slot 0 before req-hot's gen (sent
    // immediately after, on the same connection) is even read off the wire - serializing the two onto the
    // same slot instead of actually overlapping them, which would make this section pass for the wrong
    // reason (never actually exercising two slots at once).
    StageWorkerCompute compute = [&](int, const BoundaryFrame*, int32_t token, int64_t, BoundaryFrame& out,
                                    std::string&) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        out.next_token.assign(1, token + 1);
        out.n_tensors = 0;
        return true;
    };
    StageWorkerReset reset = [&](int, std::string&) { return true; };
    StageWorkerPrefill prefill = nullptr;   // the one-token prompts below never reach the prefill path

    // The fake under test: what the real --tectonic closure (generate.cpp's sampling_stage) would have
    // handed to stage_ver.set_slot_sampling(slot, ...) for each slot. GenFields.request_id (the ORIGINAL
    // string id, not EntryBridge's internal wire id - queue_gen passes `gf` through unchanged) is what
    // lets the assertion below tell "this slot's own request" apart from "whichever request last touched
    // some other slot", which is exactly the failure mode a shared, process-wide SamplerParams used to risk.
    std::mutex recorded_mu;
    std::unordered_map<int, GenFields> recorded;
    StageWorkerSetSampling set_sampling = [&](int slot, const GenFields& gf, std::string&) {
        std::lock_guard<std::mutex> lock(recorded_mu);
        recorded[slot] = gf;
        return true;
    };

    std::string worker_err;
    StageWorkerStats stats;
    std::thread worker([&] { stage_worker_run(cfg, compute, reset, prefill, &stats, worker_err, set_sampling); });

    BoundarySocket data_conn, signal_conn;
    check(data_listener.accept_one(data_conn, err), "J: data connection accepted");
    check(daemon_hello(data_conn, "test-j", 0, 1), "J: data hello");
    check(signal_listener.accept_one(signal_conn, err), "J: signal connection accepted");
    check(daemon_hello(signal_conn, "test-j", 0, 1), "J: signal hello");
    check(daemon_recv_ready(data_conn), "J: ready");

    auto recv_json = [&]() -> json {
        std::vector<uint8_t> bytes;
        std::string rerr;
        if (!data_conn.recv_frame(bytes, rerr, 1 << 20)) { check(false, "J: recv json: " + rerr); return json(); }
        return json::parse(bytes.begin(), bytes.end());
    };

    // Two concurrent admits on the same connection, each a one-token prompt (no prefill needed - the same
    // shape as section B's req-C), each through the REAL control_send_gen serializer (not hand-built JSON)
    // with its own temperature/top_p/top_k/seed - one lands in the greedy default, the other well off it,
    // so a crossed slot is not accidentally "close enough" to pass. req-cold's max_new is 5, not 1: with 1,
    // its single position can finish and free slot 0 - entirely inside one compute() call, with no chance
    // for the main loop to notice req-hot's already-arrived gen in between - before req-hot is ever
    // admitted, serializing the two onto the SAME slot instead of actually overlapping them (found by
    // running this section with max_new=1 first: it passed for the wrong reason, both landing on slot 0).
    // 5 positions at 20ms each keeps slot 0 occupied long enough for req-hot's gen, sent immediately after
    // on the same connection, to be read and admitted onto slot 1 while req-cold is still mid-generation.
    GenFields gen_cold;
    gen_cold.request_id = "req-cold";
    gen_cold.tokens = {1};
    gen_cold.max_new = 5;
    gen_cold.temperature = 0.0f;   // greedy - the unspecified convention (request_sampling's default)
    gen_cold.top_p = 1.0f;
    gen_cold.top_k = 20;
    gen_cold.seed = 0;
    check(control_send_gen(data_conn, gen_cold, err), "J: sent req-cold's gen (temperature=0, greedy)");

    GenFields gen_hot;
    gen_hot.request_id = "req-hot";
    gen_hot.tokens = {9};
    gen_hot.max_new = 1;
    gen_hot.temperature = 0.8f;
    gen_hot.top_p = 0.9f;
    gen_hot.top_k = 40;
    gen_hot.seed = 12345;
    check(control_send_gen(data_conn, gen_hot, err), "J: sent req-hot's gen (temperature=0.8)");

    std::unordered_map<std::string, bool> done_seen;
    for (int i = 0; i < 40 && (!done_seen["req-cold"] || !done_seen["req-hot"]); ++i) {
        json msg = recv_json();
        const std::string type = msg.value("type", "");
        const std::string rid = msg.value("request_id", "");
        if (type == "done" && (rid == "req-cold" || rid == "req-hot")) {
            done_seen[rid] = true;
        } else if (type != "delta") {
            check(false, "J: unexpected message while draining: " + msg.dump());
        }
    }
    check(done_seen["req-cold"] && done_seen["req-hot"], "J: both req-cold and req-hot completed");

    {
        json sd; sd["type"] = "shutdown"; sd["deadline_ms"] = 2000;
        const std::string text = sd.dump();
        std::vector<uint8_t> bytes(text.begin(), text.end());
        std::string serr;
        check(signal_conn.send_frame(bytes, serr), "J: shutdown sent");
    }
    worker.join();
    check(worker_err.empty(), "J: worker returned cleanly: " + worker_err);

    std::lock_guard<std::mutex> lock(recorded_mu);
    check(recorded.size() == 2, "J: set_sampling ran for exactly two distinct slots");
    int cold_slot = -1, hot_slot = -1;
    for (const auto& kv : recorded) {
        if (kv.second.request_id == "req-cold") cold_slot = kv.first;
        if (kv.second.request_id == "req-hot") hot_slot = kv.first;
    }
    check(cold_slot >= 0 && hot_slot >= 0 && cold_slot != hot_slot,
          "J: req-cold and req-hot landed on two different slots");
    if (cold_slot >= 0) {
        const auto& g = recorded[cold_slot];
        check(g.temperature == 0.0f && g.top_p == 1.0f && g.top_k == 20 && g.seed == 0,
              "J: req-cold's slot got req-cold's own (greedy) sampling, untouched by req-hot");
    }
    if (hot_slot >= 0) {
        const auto& g = recorded[hot_slot];
        check(g.temperature == 0.8f && g.top_p == 0.9f && g.top_k == 40 && g.seed == 12345,
              "J: req-hot's slot got req-hot's own sampling, untouched by req-cold");
    }
}

}  // namespace

int main() {
    section_a();
    section_b();
    section_c();
    section_d();
    section_e();
    section_f();
    section_g();
    section_h();
    section_i();
    section_j();
    std::fprintf(stderr, "\n%d checks, %d failed\n", g_checks, g_failed);
    return g_failed == 0 ? 0 : 1;
}
