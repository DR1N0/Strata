// Copyright (c) 2026 the Tectonic contributors (MIT).
// CPU-only split prefix resume and capture: two real stage_worker_run loops, fake slot
// histories and cache candidates, and a loopback relay that checks and forwards the frames.
// Build and run from the Strata repository root (POSIX):
//   clang++ -std=c++20 -O1 -I engine/include -I engine/third_party/strata-llama/vendor -I engine/src/program \
//     -pthread tools/test_prefix_resume_ring.cpp engine/src/core/boundary_wire.cpp \
//     engine/src/core/boundary_socket.cpp engine/src/core/control_wire.cpp engine/src/core/entry_bridge.cpp \
//     -o /tmp/test_prefix_resume_ring
//   /tmp/test_prefix_resume_ring
#include "stage_worker.hpp"
#include "strata/core/control_wire.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <numeric>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

using namespace strata::core;
using namespace strata::program;
using json = nlohmann::json;

namespace {

constexpr int64_t kSplit = 24, kTailEnd = 48, kPrefixN = 3;
constexpr uint64_t kSession = 82, kModel = 782;
constexpr int kTimeoutMs = 3000;
const std::vector<int32_t> kCached{11, 12, 13};
const std::vector<int32_t> kPrompt{11, 12, 13, 14, 15, 16};

// Fail fast even if a worker is still waiting for a frame. Socket I/O is bounded;
// a missing frame should fail the test, not strand a worker during teardown.
void require(bool ok, const std::string& what, const std::string& err = {}) {
    if (ok) return;
    std::fprintf(stderr, "FAIL: %s%s%s\n", what.c_str(), err.empty() ? "" : ": ", err.c_str());
    std::fflush(stderr);
    std::_Exit(EXIT_FAILURE);
}

std::vector<uint8_t> recv_bytes(BoundarySocket& socket, const std::string& expected) {
    std::vector<uint8_t> bytes;
    std::string err;
    require(socket.recv_frame(bytes, err, 1 << 20), "receive " + expected, err);
    return bytes;
}

json recv_json(BoundarySocket& socket, const std::string& expected) {
    const auto bytes = recv_bytes(socket, expected);
    auto message = json::parse(bytes, nullptr, false);
    require(message.is_object(), "expected JSON " + expected);
    return message;
}

void hello(BoundarySocket& socket, const StageWorkerConfig& cfg, const char* channel) {
    const auto label = cfg.instance_id + " " + channel;
    HelloFields fields;
    std::string type, err;
    require(socket.set_timeouts(kTimeoutMs, kTimeoutMs, err), label + " timeouts", err);
    require(control_recv_hello(socket, fields, type, err), label + " hello", err);
    require(type == "hello" && fields.instance_id == cfg.instance_id && fields.layer_begin == cfg.lo &&
            fields.layer_end == cfg.hi && fields.batch == 1, label + " hello identity");
    require(control_send_hello_ok(socket, cfg.instance_id, err), label + " hello_ok", err);
}

struct Worker {
    StageWorkerConfig cfg;
    BoundarySocket data, signal;
    std::thread thread;
    std::string err;
    bool ok = false;

    void start(StageWorkerCompute compute, StageWorkerReset reset, StageWorkerPrefill prefill) {
        BoundarySocket data_listener, signal_listener;
        std::string io_err;
        require(data_listener.listen_on(0, cfg.worker_data_port, io_err), "listen for data", io_err);
        require(signal_listener.listen_on(0, cfg.worker_signal_port, io_err), "listen for signal", io_err);
        require(data_listener.set_timeouts(kTimeoutMs, kTimeoutMs, io_err), "data listener timeout", io_err);
        require(signal_listener.set_timeouts(kTimeoutMs, kTimeoutMs, io_err), "signal listener timeout", io_err);
        thread = std::thread([this, compute = std::move(compute), reset = std::move(reset), prefill = std::move(prefill)] {
            ok = stage_worker_run(cfg, compute, reset, prefill, nullptr, err);
        });
        require(data_listener.accept_one(data, io_err), cfg.instance_id + " accept data", io_err);
        hello(data, cfg, "data");
        require(signal_listener.accept_one(signal, io_err), cfg.instance_id + " accept signal", io_err);
        hello(signal, cfg, "signal");
        require(recv_json(data, "ready").value("type", "") == std::string("ready"), cfg.instance_id + " ready");
    }

    void stop() {
        const std::string shutdown = R"({"type":"shutdown","deadline_ms":2000})";
        std::string io_err;
        require(signal.send_frame({shutdown.begin(), shutdown.end()}, io_err), cfg.instance_id + " shutdown", io_err);
        thread.join();
        require(ok && err.empty(), cfg.instance_id + " clean shutdown", err);
    }
};

struct RelayFrame {
    std::vector<uint8_t> bytes;
    BoundaryFrame frame;
};

RelayFrame receive(Worker& source, uint16_t kind, const char* label) {
    RelayFrame message;
    const auto expected = source.cfg.instance_id + " " + label;
    message.bytes = recv_bytes(source.data, expected);
    std::string err;
    require(boundary_deserialize(message.bytes.data(), message.bytes.size(), message.frame, err), expected, err);
    const auto& f = message.frame;
    require(f.kind == kind, expected + ": got kind " + std::to_string(f.kind) + " at " + std::to_string(f.pos0));
    require(f.session_id == kSession && f.layer_begin == source.cfg.lo && f.layer_end == source.cfg.hi,
            expected + " session and producer range");
    return message;
}

void forward(const RelayFrame& message, Worker& destination) {
    std::string err;
    require(destination.data.send_frame(message.bytes, err), "relay to " + destination.cfg.instance_id, err);
}

void send_boundary(const BoundaryFrame& f, Worker& destination) {
    RelayFrame message;
    std::string err;
    require(boundary_serialize(f, message.bytes, err), "serialize injected boundary frame", err);
    forward(message, destination);
}

void cancel_signal(Worker& worker, const std::string& request, const char* status) {
    const auto signal = json{{"type", "cancel"}, {"request_id", request}}.dump();
    std::string err;
    require(worker.signal.send_frame({signal.begin(), signal.end()}, err), "send named cancel", err);
    const auto ack = recv_json(worker.signal, "cancel acknowledgement");
    require(ack.value("type", "") == std::string("cancel_ack") && ack.value("request_id", "") == request &&
            ack.value("status", "") == status, worker.cfg.instance_id + " cancel status for " + request);
}

void expect_error(Worker& worker, const std::string& request, const char* code) {
    const auto error = recv_json(worker.data, code);
    require(error.value("type", "") == std::string("error") && error.value("request_id", "") == request &&
            error.value("code", "") == code, worker.cfg.instance_id + " error for " + request);
}

// Only used for a positive condition (a one-way terminal has no reply). Never infer
// that a delayed frame was ignored because a sleep elapsed.
void await(const std::atomic<int>& counter, int expected, const char* what) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kTimeoutMs);
    while (counter.load() < expected && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    require(counter.load() == expected, what);
}

void same_attempt(const BoundaryFrame& f, const BoundaryFrame& proposal) {
    require(f.request_id == proposal.request_id && f.session_id == proposal.session_id &&
            f.prefix_origin == proposal.prefix_origin && f.model_fingerprint == proposal.model_fingerprint &&
            f.n_tensors == 0, "prefix control retains attempt identity and carries no tensors");
}

struct History {
    std::vector<int32_t> resident;
    int restores = 0;
    std::atomic<int> resets{0};

    bool restore(int slot, const BoundaryFrame& f, const std::atomic<bool>& cancelled, bool hit) {
        ++restores;
        if (slot != 0 || f.pos0 != kPrefixN || f.next_token != kCached || cancelled.load()) return false;
        // A miss can dirty the slot. Append below fails unless cold prefill really starts from an empty slot.
        resident = hit ? kCached : std::vector<int32_t>{kCached.front()};
        return hit;
    }

    bool reset(int slot, std::string& err) {
        if (slot != 0) { err = "reset of wrong slot"; return false; }
        resident.clear();
        ++resets;
        return true;
    }

    bool append(int slot, int64_t pos, const int32_t* tokens, int64_t n, std::string& err) {
        if (slot != 0 || pos < 0 || pos != static_cast<int64_t>(resident.size()) || n <= 0 ||
            n > static_cast<int64_t>(kPrompt.size()) - pos ||
            !std::equal(tokens, tokens + n, kPrompt.begin() + pos)) {
            err = "wrong slot, absolute position or tokens for fake history (offset " + std::to_string(pos) +
                  ", resident " + std::to_string(resident.size()) + ")";
            return false;
        }
        resident.insert(resident.end(), tokens, tokens + n);
        return true;
    }
};

struct CaptureAudit {
    std::atomic<int> captures{0}, publications{0}, destructions{0};
    std::atomic<uint64_t> captured_request{0}, published_request{0};

    struct Candidate {
        CaptureAudit& audit;
        const uint64_t request;
        Candidate(CaptureAudit& audit, uint64_t request) : audit(audit), request(request) {}
        ~Candidate() { ++audit.destructions; }
        void publish() {
            audit.published_request.store(request);
            ++audit.publications;
        }
    };

    std::function<void()> capture(int slot, const BoundaryFrame& track, const History& history,
                                  const std::vector<int32_t>& conditioning, const std::string& origin, bool hit) {
        require(slot == 0 && track.kind == kBoundaryPrefixTrack && track.session_id == kSession &&
                track.prefix_origin == origin && track.model_fingerprint == kModel && track.n_tensors == 0 &&
                track.rows == static_cast<int64_t>(conditioning.size()) && track.pos0 == track.rows &&
                track.next_token == conditioning, "capture gets the exact prefix Track");
        require(history.resident == conditioning, "capture sees precisely the inputs before the first verifier row");
        captured_request.store(track.request_id);
        ++captures;
        if (!hit) return {};
        return [candidate = std::make_shared<Candidate>(*this, track.request_id)] { candidate->publish(); };
    }
};

enum class Resume { cold, warm, tail_miss };
enum class Finish { complete, end_without_tail_publish, cancel_prepare, cancel_capture };

void run_ring(const std::string& name, Resume resume, int64_t last, bool armed = false,
              Finish finish = Finish::complete, bool tail_capture_hit = true) {
    const std::vector<int32_t> prompt(kPrompt.begin(), kPrompt.begin() + last + 1);
    const std::vector<int32_t> conditioning(prompt.begin(), prompt.end() - 1);
    const bool prepare_enabled = resume != Resume::cold;
    const bool tail_hit = resume == Resume::warm;
    std::fprintf(stderr, "[%s]\n", name.c_str());
    const int64_t first = tail_hit ? kPrefixN : 0;
    const int64_t n_prefill = last - first;
    const std::vector<int32_t> prefill_tokens(prompt.begin() + first, prompt.end() - 1);
    const auto sample = std::accumulate(prompt.begin(), prompt.end(), int32_t{0});
    History head_history, tail_history;
    CaptureAudit head_capture, tail_capture;
    std::atomic<bool> head_work_allowed{!prepare_enabled};
    EntryBridge bridge;
    Worker head, tail;
    head.cfg.instance_id = "prefix-ring-head";
    head.cfg.lo = 0;
    head.cfg.hi = kSplit;
    head.cfg.entry_bridge = &bridge;
    head.cfg.prefix_tail_hi = kTailEnd;
    head.cfg.prefix_model_fingerprint = kModel;
    head.cfg.prefix_candidate = [&](const GenFields& gf) -> int64_t {
        return prepare_enabled && gf.session_id == kSession && gf.frontend_instance_id == "ring-test-frontend" &&
               gf.tokens.size() > kCached.size() && std::equal(kCached.begin(), kCached.end(), gf.tokens.begin())
               ? kPrefixN : 0;
    };
    head.cfg.prefix_restore = [&](int slot, const BoundaryFrame& f, const std::atomic<bool>& cancelled) {
        return head_history.restore(slot, f, cancelled, true);
    };
    tail.cfg.instance_id = "prefix-ring-tail";
    tail.cfg.lo = kSplit;
    tail.cfg.hi = kTailEnd;
    tail.cfg.prefix_model_fingerprint = kModel;
    tail.cfg.prefix_restore = [&](int slot, const BoundaryFrame& f, const std::atomic<bool>& cancelled) {
        return tail_history.restore(slot, f, cancelled, tail_hit);
    };
    head.cfg.prefix_lease = tail.cfg.prefix_lease = std::chrono::seconds(10);
    if (!prepare_enabled && !armed) {
        head.cfg.prefix_candidate = {};
        head.cfg.prefix_restore = {};
        tail.cfg.prefix_restore = {};
    }
    if (armed) {
        head.cfg.prefix_capture = [&](int slot, const BoundaryFrame& track) {
            return head_capture.capture(slot, track, head_history, conditioning, head.cfg.instance_id, true);
        };
        tail.cfg.prefix_capture = [&](int slot, const BoundaryFrame& track) {
            return tail_capture.capture(slot, track, tail_history, conditioning, head.cfg.instance_id, tail_capture_hit);
        };
    }

    head.start(
        [&](int slot, const BoundaryFrame* input, int32_t token, int64_t pos, BoundaryFrame& out, std::string& err) {
            if (!head_work_allowed.load() || input || pos != last) {
                err = "head decode before the returning control or at the wrong offset";
                return false;
            }
            if (!head_history.append(slot, pos, &token, 1, err)) return false;
            if (!boundary_frame_alloc(out, 1, {"R"}, {1})) { err = "allocate head decode R"; return false; }
            out.storage[0] = static_cast<float>(token);
            out.next_token = {token};
            return true;
        },
        [&](int slot, std::string& err) { return head_history.reset(slot, err); },
        [&](int slot, const int32_t* tokens, int64_t n, int64_t pos, const float* hand, int64_t elems,
            const std::atomic<bool>*, const StageWorkerEmit& emit, std::string& err) {
            if (!head_work_allowed.load() || hand || elems != 0 || pos != first || n != n_prefill) {
                err = "head prefill before the returning control or with the wrong suffix";
                return false;
            }
            if (!head_history.append(slot, pos, tokens, n, err)) return false;
            BoundaryFrame header;
            header.kind = kBoundaryRequest;
            // As with the real prefill callback, the worker supplies the absolute offset in this header.
            header.rows = n;
            header.next_token.assign(tokens, tokens + n);
            if (!emit(header)) { err = "emit request header"; return false; }
            // Metal split can emit one row per chunk, including during cold prefill.
            for (int64_t i = 0; i < n; ++i) {
                BoundaryFrame chunk;
                chunk.kind = kBoundaryPrompt;
                chunk.pos0 = pos + i;
                if (!boundary_frame_alloc(chunk, 1, {"R"}, {1})) { err = "allocate head prompt R"; return false; }
                chunk.storage[0] = static_cast<float>(tokens[i]);
                if (!emit(chunk)) { err = "emit prompt chunk"; return false; }
            }
            return true;
        });
    tail.start(
        [&](int slot, const BoundaryFrame* input, int32_t token, int64_t pos, BoundaryFrame& out, std::string& err) {
            const auto* r = input ? input->find("R") : nullptr;
            if (pos != last || !r || r->rows != 1 || r->elems_per_row != 1 || r->host[0] != token) {
                err = "tail decode got the wrong offset or R";
                return false;
            }
            if (!tail_history.append(slot, pos, &token, 1, err)) return false;
            // Only the tail samples. The result depends on the entire history, not just its last row.
            out.next_token = {std::accumulate(tail_history.resident.begin(), tail_history.resident.end(), int32_t{0})};
            return true;
        },
        [&](int slot, std::string& err) { return tail_history.reset(slot, err); },
        [&](int slot, const int32_t* tokens, int64_t n, int64_t pos, const float* hand, int64_t elems,
            const std::atomic<bool>*, const StageWorkerEmit&, std::string& err) {
            if (!hand || elems != 1 || pos != first || n != n_prefill || !std::equal(tokens, tokens + n, hand)) {
                err = "tail prefill got the wrong suffix or R";
                return false;
            }
            return tail_history.append(slot, pos, tokens, n, err);
        });

    auto relay_turn = [&](const std::string& request, Finish action, const BoundaryFrame* stale)
        -> std::optional<BoundaryFrame> {
        head_work_allowed.store(!prepare_enabled);
        const int resets = tail_history.resets.load();
        GenFields gen;
        gen.request_id = request;
        gen.session_id = kSession;
        gen.tokens = prompt;
        gen.max_new = 1;
        gen.frontend_instance_id = "ring-test-frontend";
        std::string err;
        require(control_send_gen(head.data, gen, err), "send JSON gen", err);

        uint64_t request_id = 0;
        if (prepare_enabled) {
            const auto prepare = receive(head, kBoundaryPrefixPrepare, "prepare before any work");
            const auto& proposal = prepare.frame;
            request_id = proposal.request_id;
            require(proposal.prefix_origin == head.cfg.instance_id && proposal.model_fingerprint == kModel &&
                    proposal.pos0 == kPrefixN && proposal.rows == kPrefixN && proposal.next_token == kCached &&
                    proposal.n_tensors == 0, "prepare describes the exact cached prefix");
            forward(prepare, tail);
            const auto response = receive(tail, tail_hit ? kBoundaryPrefixPrepare : kBoundaryPrefixMiss,
                                          tail_hit ? "prepare ACK" : "explicit miss");
            same_attempt(response.frame, proposal);
            require(response.frame.pos0 == kPrefixN && response.frame.next_token == kCached,
                    "tail responds to exact prefix");

            // While the response is held, no data frame can precede this batch_full reply.
            auto busy_gen = gen;
            busy_gen.request_id += "-busy-probe";
            require(control_send_gen(head.data, busy_gen, err), "send busy probe before returning tail response", err);
            expect_error(head, busy_gen.request_id, "batch_full");

            if (action == Finish::cancel_prepare) cancel_signal(head, request, "accepted");
            if (tail_hit && action != Finish::cancel_prepare) {
                head_work_allowed.store(true);
                forward(response, head);
                const auto start = receive(head, kBoundaryPrefixStart, "start before suffix frames");
                same_attempt(start.frame, proposal);
                require(start.frame.pos0 == kPrefixN && start.frame.next_token == kCached,
                        "start authorizes that exact suffix");
                forward(start, tail);
            } else {
                forward(response, head); // a late successful preparation must lose to cancellation
                const auto reset = receive(head, kBoundaryPrefixReset, "reset before cold work or cancellation");
                same_attempt(reset.frame, proposal);
                forward(reset, tail);
                const auto reset_ack = receive(tail, kBoundaryPrefixReset, "reset ACK");
                same_attempt(reset_ack.frame, proposal);
                require(tail_history.resets.load() == resets + 1, "tail clears its slot before echoing reset");
                head_work_allowed.store(action != Finish::cancel_prepare);
                forward(reset_ack, head);
                if (action == Finish::cancel_prepare) {
                    expect_error(head, request, "cancelled");
                    return std::nullopt;
                }
            }
        }

        BoundaryFrame track;
        if (armed) {
            const auto message = receive(head, kBoundaryPrefixTrack, "track before any prompt or verifier data");
            track = message.frame;
            if (!prepare_enabled) request_id = track.request_id;
            require(track.request_id == request_id && track.prefix_origin == head.cfg.instance_id &&
                    track.model_fingerprint == kModel && track.pos0 == last && track.rows == last &&
                    track.next_token == conditioning && track.n_tensors == 0,
                    "track describes the full conditioning prefix, not just the restored span or suffix");
            forward(message, tail);
        }

        if (n_prefill > 0) {
            const auto header = receive(head, kBoundaryRequest, "prefill header");
            if (!prepare_enabled && !armed) request_id = header.frame.request_id;
            require(header.frame.request_id == request_id && header.frame.pos0 == first &&
                    header.frame.rows == n_prefill && header.frame.next_token == prefill_tokens &&
                    header.frame.n_tensors == 0, "prefill header carries the right absolute offset and tokens");
            forward(header, tail);
            for (int64_t row = 0; row < n_prefill; ++row) {
                const auto chunk = receive(head, kBoundaryPrompt, "prefill R row");
                require(chunk.frame.request_id == request_id && chunk.frame.pos0 == first + row &&
                        chunk.frame.rows == 1 && chunk.frame.find("R"), "prefill row has the right absolute offset");
                forward(chunk, tail);
            }
        }
        const auto decode = receive(head, kBoundaryRows, "head's final prompt position");
        require(decode.frame.request_id == request_id && decode.frame.pos0 == last && decode.frame.find("R"),
                "head hands the tail its final prompt position");
        if (stale) {
            require(stale->request_id != request_id, "recovery request has a fresh wire ID");
            // Delayed terminals must not affect the new tracked request, even with the same prefix.
            auto late = *stale;
            late.kind = kBoundaryPrefixPublish;
            send_boundary(late, tail);
            send_boundary(*stale, tail);
            auto wrong_origin = track;
            wrong_origin.kind = kBoundaryPrefixAbort;
            wrong_origin.prefix_origin += "-unrelated";
            send_boundary(wrong_origin, tail);
            auto wrong_prefix = track;
            wrong_prefix.kind = kBoundaryPrefixAbort;
            ++wrong_prefix.next_token.back();
            send_boundary(wrong_prefix, tail);
        }
        forward(decode, tail);
        const auto token = receive(tail, kBoundaryRows, "tail's sampled token");
        require(token.frame.request_id == request_id && token.frame.pos0 == last && token.frame.n_tensors == 0 &&
                token.frame.next_token == std::vector<int32_t>{sample}, "tail samples from the full, correct history");

        const int prior = stale ? 1 : 0;
        if (armed) {
            require(head_capture.captures.load() == prior + 1 && tail_capture.captures.load() == prior + 1 &&
                    head_capture.captured_request.load() == request_id && tail_capture.captured_request.load() == request_id,
                    "each stage captures exactly once for this wire ID before the sample is returned");
            require(head_capture.publications.load() == 0 && tail_capture.publications.load() == 0 &&
                    head_capture.destructions.load() == prior && tail_capture.destructions.load() == prior,
                    "candidate closures remain alive and unpublished while the sample is held");
            cancel_signal(head, request + "-unrelated", "unknown");
            cancel_signal(tail, request + "-unrelated", "unknown");
        }
        auto check_terminal = [&](const BoundaryFrame& terminal) {
            same_attempt(terminal, track);
            require(terminal.pos0 == last && terminal.rows == last && terminal.next_token == conditioning,
                    "tagged terminal carries the same exact prefix as Track");
        };
        if (action == Finish::cancel_capture) {
            cancel_signal(head, request, "accepted");
            const auto abort = receive(head, kBoundaryPrefixAbort, "abort before error, not publish");
            check_terminal(abort.frame);
            forward(abort, tail);
            expect_error(head, request, "cancelled");
            await(head_capture.destructions, 1, "head discarded its unpublished candidate");
            await(tail_capture.destructions, 1, "tail discarded its unpublished candidate on Abort");
            require(head_capture.publications.load() == 0 && tail_capture.publications.load() == 0,
                    "neither candidate publishes on cancellation");
            forward(token, head); // in flight when cancellation won; the recovery turn fences its processing
            return abort.frame;
        }
        forward(token, head);

        const auto delta = recv_json(head.data, "delta");
        require(delta.value("type", "") == std::string("delta") && delta.value("request_id", "") == request &&
                delta.value("token", -1) == sample, "head reports the tail's single delta");
        const auto done = recv_json(head.data, "done");
        require(done.value("type", "") == std::string("done") && done.value("request_id", "") == request &&
                done.value("tokens", std::vector<int32_t>{}) == std::vector<int32_t>{sample}, "head reports done");
        if (armed) {
            const auto stats = done.value("stats", json::object());
            require(stats.value("reused_tokens", -1) == first && stats.value("computed_tokens", -1) == last + 1 - first,
                    "done reports actual shared prefix and computed prompt, not summed by stage");
            const auto publish = receive(head, kBoundaryPrefixPublish, "publish after done and before END");
            check_terminal(publish.frame);
            await(head_capture.publications, 1, "head publishes once after completion");
            require(head_capture.published_request.load() == request_id && tail_capture.publications.load() == 0,
                    "head publishes this wire ID, tail has not seen Publish yet");
            if (action != Finish::end_without_tail_publish) {
                forward(publish, tail);
                if (tail_capture_hit) {
                    await(tail_capture.publications, 1, "tail publishes on the tagged Publish alone");
                    require(tail_capture.published_request.load() == request_id, "tail publishes the matching candidate");
                }
            }
        } else {
            require(!done.contains("stats"), "untracked requests do not invent cache statistics");
        }
        const auto end = receive(head, kBoundaryEnd, "terminal boundary frame");
        require(end.frame.request_id == request_id, "end closes the same ring request");
        forward(end, tail);
        if (armed && tail_capture_hit)
            await(tail_capture.destructions, prior + 1, "tail releases the candidate before teardown");
        auto fence = gen;
        fence.request_id += "-terminal-fence";
        fence.tokens.clear();
        require(control_send_gen(head.data, fence, err), "send head data fence", err);
        expect_error(head, fence.request_id, "invalid_request");
        cancel_signal(head, request, "unknown");
        return std::nullopt;
    };

    const auto aborted = relay_turn(name, finish, nullptr);
    if (aborted) relay_turn(name + "-recovery", Finish::complete, &*aborted);
    head.stop();
    tail.stop();
    const int turns = aborted ? 2 : 1;
    require(bridge.in_flight() == 0 && head_history.restores == (prepare_enabled ? turns : 0) &&
            tail_history.restores == head_history.restores, "requests release and both stages try the expected restores");
    if (finish == Finish::cancel_prepare) {
        require(head_history.resident.empty() && tail_history.resident.empty() &&
                head_capture.captures.load() == 0 && tail_capture.captures.load() == 0,
                "late prepare hit cannot dispatch or capture after a named cancel");
    } else {
        require(head_history.resident == prompt && tail_history.resident == prompt,
                "both stages finish the full history");
        const bool tail_publishes = armed && tail_capture_hit && finish != Finish::end_without_tail_publish;
        require(head_capture.publications.load() == (armed ? 1 : 0) &&
                tail_capture.publications.load() == (tail_publishes ? 1 : 0) &&
                head_capture.destructions.load() == (armed ? turns : 0) &&
                tail_capture.destructions.load() == (armed && tail_capture_hit ? turns : 0),
                "every candidate is destroyed; only a stage receiving its normal terminal publishes");
    }
    std::fprintf(stderr, "  ok\n");
}

// The lease currently includes head-local restore and the subsequent reset exchange. These
// probes deliberately block a chosen operation past the same deadline without dropping bytes.
// They reproduce timeout mechanisms, not the cause of the real post-restart LAN failure.
enum class SlowOperation { head_restore, response_return, head_reset };

void run_deadline_probe(SlowOperation slow) {
    const char* label = slow == SlowOperation::head_restore ? "deadline-in-local-restore" :
                        slow == SlowOperation::response_return ? "deadline-in-returning-miss" : "deadline-in-head-reset";
    std::fprintf(stderr, "[%s]\n", label);
    std::mutex timer_mu;
    std::condition_variable timer_cv;
    auto delay = [&] {
        std::unique_lock<std::mutex> lock(timer_mu);
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(180);
        timer_cv.wait_until(lock, until, [] { return false; });
    };
    std::atomic<int> computes{0}, head_resets{0}, tail_restores{0};
    EntryBridge bridge;
    Worker head, tail;
    head.cfg.instance_id = "deadline-head";
    head.cfg.lo = 0; head.cfg.hi = kSplit;
    head.cfg.entry_bridge = &bridge;
    head.cfg.prefix_tail_hi = kTailEnd;
    head.cfg.prefix_model_fingerprint = kModel;
    head.cfg.prefix_lease = std::chrono::milliseconds(80);
    head.cfg.prefix_candidate = [](const GenFields&) { return kPrefixN; };
    head.cfg.prefix_restore = [&](int, const BoundaryFrame&, const std::atomic<bool>&) {
        if (slow == SlowOperation::head_restore) delay();
        return true;
    };
    tail.cfg.instance_id = "deadline-tail";
    tail.cfg.lo = kSplit; tail.cfg.hi = kTailEnd;
    tail.cfg.prefix_lease = std::chrono::seconds(2);
    tail.cfg.prefix_restore = [&](int, const BoundaryFrame&, const std::atomic<bool>&) {
        ++tail_restores;
        return false; // a restarted tail has no snapshot
    };
    StageWorkerCompute compute = [&](int, const BoundaryFrame*, int32_t, int64_t, BoundaryFrame&, std::string&) {
        ++computes;
        return true;
    };
    StageWorkerPrefill prefill = [&](int, const int32_t*, int64_t, int64_t, const float*, int64_t,
                                    const std::atomic<bool>*, const StageWorkerEmit&, std::string&) {
        ++computes;
        return true;
    };
    head.start(compute, [&](int, std::string&) {
        ++head_resets;
        if (slow == SlowOperation::head_reset) delay();
        return true;
    }, prefill);
    tail.start(compute, [](int, std::string&) { return true; }, prefill);
    GenFields gen;
    gen.request_id = label;
    gen.session_id = kSession;
    gen.frontend_instance_id = "deadline-frontend";
    gen.tokens = kPrompt;
    gen.max_new = 1;
    std::string err;
    require(control_send_gen(head.data, gen, err), "send deadline probe", err);
    const auto prepare = receive(head, kBoundaryPrefixPrepare, "prefix proposal");
    if (slow != SlowOperation::head_restore) {
        forward(prepare, tail);
        const auto miss = receive(tail, kBoundaryPrefixMiss, "tail's explicit miss");
        same_attempt(miss.frame, prepare.frame);
        if (slow == SlowOperation::response_return) delay();
        forward(miss, head);
        if (slow == SlowOperation::head_reset) {
            const auto reset = receive(head, kBoundaryPrefixReset, "reset sent after slow local reset");
            same_attempt(reset.frame, prepare.frame);
        }
    }
    const auto error = recv_json(head.data, "prefix_unavailable terminal");
    const auto message = error.value("message", std::string{});
    require(error.value("type", "") == "error" && error.value("request_id", "") == label &&
            error.value("code", "") == "prefix_unavailable", "exact timeout terminal");
    require(message.find(slow == SlowOperation::head_reset ? "phase=resetting" : "phase=preparing") != std::string::npos &&
            message.find("reason=deadline") != std::string::npos, "timeout identifies the actual phase and reason");
    head.thread.join();
    require(!head.ok && head.err == "worker: timed out waiting for prefix cleanup" && bridge.in_flight() == 0,
            "timeout fails the worker and releases the request once");
    tail.stop();
    require(computes.load() == 0 && head_resets.load() == (slow == SlowOperation::head_reset ? 1 : 0) &&
            tail_restores.load() == (slow == SlowOperation::head_restore ? 0 : 1),
            "budget exhaustion never authorized prefix or cold computation");
    std::fprintf(stderr, "  ok: %s (no data dropped, no model work)\n", message.c_str());
}

} // namespace

int main() {
    run_ring("unarmed-warm", Resume::warm, kPrefixN + 2);
    run_ring("unarmed-cold", Resume::cold, kPrefixN + 2);
    run_ring("armed-cold", Resume::cold, kPrefixN + 2, true);
    run_ring("armed-cold-one-row", Resume::cold, 1, true);
    run_ring("armed-warm-one-suffix-row", Resume::warm, kPrefixN + 1, true);
    run_ring("armed-warm-zero-suffix-rows", Resume::warm, kPrefixN, true);
    run_ring("armed-tail-restore-miss", Resume::tail_miss, kPrefixN + 2, true);
    run_ring("armed-tail-capture-miss", Resume::warm, kPrefixN + 1, true, Finish::complete, false);
    run_ring("tail-end-without-publish", Resume::cold, kPrefixN + 2, true, Finish::end_without_tail_publish);
    run_ring("cancel-before-ready", Resume::warm, kPrefixN + 2, true, Finish::cancel_prepare);
    run_ring("cancel-after-capture", Resume::warm, kPrefixN + 1, true, Finish::cancel_capture);
    run_deadline_probe(SlowOperation::head_restore);
    run_deadline_probe(SlowOperation::response_return);
    run_deadline_probe(SlowOperation::head_reset);
}
