// Copyright (c) 2026 the Tectonic contributors (MIT).
// CPU-only split prefix resume: two real stage_worker_run loops, fake slot histories,
// and a loopback daemon relay that checks each hop and forwards the original bytes.
// Build from the repository root (POSIX):
//   clang++ -std=c++20 -O1 -I engine/include -I engine/third_party/strata-llama/vendor -I engine/src/program \
//     -pthread tools/test_prefix_resume_ring.cpp engine/src/core/boundary_wire.cpp \
//     engine/src/core/boundary_socket.cpp engine/src/core/control_wire.cpp engine/src/core/entry_bridge.cpp \
//     -o /tmp/test_prefix_resume_ring
#include "stage_worker.hpp"
#include "strata/core/control_wire.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <numeric>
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

void run_ring(bool tail_hit, bool cancel = false, int64_t suffix_rows = 2, bool prefix_enabled = true) {
    const int64_t last = kPrefixN + suffix_rows;
    const std::vector<int32_t> prompt(kPrompt.begin(), kPrompt.begin() + last + 1);
    const std::string request = !prefix_enabled ? "cold-without-prefix-hooks" : cancel ? "cancel-before-ready" :
        tail_hit ? "warm-" + std::to_string(suffix_rows) + "-prefill-rows" : "tail-miss";
    std::fprintf(stderr, "[%s]\n", request.c_str());
    const int64_t first = tail_hit ? kPrefixN : 0;
    const int64_t n_prefill = last - first;
    const std::vector<int32_t> prefill_tokens(prompt.begin() + first, prompt.end() - 1);
    const auto sample = std::accumulate(prompt.begin(), prompt.end(), int32_t{0});
    History head_history, tail_history;
    std::atomic<bool> head_work_allowed{!prefix_enabled};
    EntryBridge bridge;
    Worker head, tail;
    head.cfg.instance_id = "prefix-ring-head";
    head.cfg.lo = 0;
    head.cfg.hi = kSplit;
    head.cfg.entry_bridge = &bridge;
    head.cfg.prefix_tail_hi = kTailEnd;
    head.cfg.prefix_model_fingerprint = kModel;
    head.cfg.prefix_candidate = [&](const GenFields& gf) -> int64_t {
        return gf.session_id == kSession && gf.frontend_instance_id == "ring-test-frontend" &&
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
    if (!prefix_enabled) {
        head.cfg.prefix_candidate = {};
        head.cfg.prefix_restore = {};
        tail.cfg.prefix_restore = {};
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

    GenFields gen;
    gen.request_id = request;
    gen.session_id = kSession;
    gen.tokens = prompt;
    gen.max_new = 1;
    gen.frontend_instance_id = "ring-test-frontend";
    std::string err;
    require(control_send_gen(head.data, gen, err), "send JSON gen", err);

    uint64_t request_id = 0;
    if (prefix_enabled) {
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
        require(response.frame.pos0 == kPrefixN && response.frame.next_token == kCached, "tail responds to exact prefix");

        // Hold the response across another request. A data frame that escaped the gate would arrive
        // ahead of batch_full, and the compute callbacks also reject an early invocation.
        auto busy_gen = gen;
        busy_gen.request_id += "-busy-probe";
        require(control_send_gen(head.data, busy_gen, err), "send busy probe before returning tail response", err);
        const auto busy = recv_json(head.data, "batch_full while tail response is held");
        require(busy.value("type", "") == std::string("error") && busy.value("request_id", "") == busy_gen.request_id &&
                busy.value("code", "") == std::string("batch_full"), "head is active but has not started work");

        if (cancel) {
            const auto signal = json{{"type", "cancel"}, {"request_id", request}}.dump();
            require(head.signal.send_frame({signal.begin(), signal.end()}, err), "cancel while preparing", err);
            const auto ack = recv_json(head.signal, "cancel acknowledgement");
            require(ack.value("type", "") == std::string("cancel_ack") && ack.value("status", "") == std::string("accepted"),
                    "head has associated the named cancellation with its prepared slot");
            forward(response, head); // late successful preparation must lose to cancellation
            const auto reset = receive(head, kBoundaryPrefixReset, "cancel reset (not suffix)");
            same_attempt(reset.frame, proposal);
            forward(reset, tail);
            const auto reset_ack = receive(tail, kBoundaryPrefixReset, "cancel reset ACK");
            same_attempt(reset_ack.frame, proposal);
            require(tail_history.resets.load() == 1, "tail cleared before acknowledging the cancel reset");
            forward(reset_ack, head);
            const auto cancelled = recv_json(head.data, "cancelled");
            require(cancelled.value("type", "") == std::string("error") && cancelled.value("request_id", "") == request &&
                    cancelled.value("code", "") == std::string("cancelled"), "cancellation publishes one error after cleanup");
            head.stop();
            tail.stop();
            require(bridge.in_flight() == 0 && head_history.resident.empty() && tail_history.resident.empty(),
                    "cancellation releases the request and both prepared states");
            std::fprintf(stderr, "  ok: late hit cannot dispatch after a named cancel\n");
            return;
        }

        if (tail_hit) {
            head_work_allowed.store(true);
            forward(response, head);
            const auto start = receive(head, kBoundaryPrefixStart, "start before suffix frames");
            same_attempt(start.frame, proposal);
            require(start.frame.pos0 == kPrefixN && start.frame.next_token == kCached, "start authorizes that exact suffix");
            forward(start, tail);
        } else {
            forward(response, head);
            const auto reset = receive(head, kBoundaryPrefixReset, "reset before cold frames");
            same_attempt(reset.frame, proposal);
            forward(reset, tail);
            const auto reset_ack = receive(tail, kBoundaryPrefixReset, "reset ACK");
            same_attempt(reset_ack.frame, proposal);
            require(tail_history.resets.load() == 1, "tail clears its partial restore before echoing reset");
            head_work_allowed.store(true);
            forward(reset_ack, head);
        }

    }

    if (n_prefill > 0) {
        const auto header = receive(head, kBoundaryRequest, "prefill header");
        if (!prefix_enabled) request_id = header.frame.request_id;
        require(header.frame.request_id == request_id && header.frame.pos0 == first &&
                header.frame.rows == n_prefill && header.frame.next_token == prefill_tokens && header.frame.n_tensors == 0,
                "prefill header carries the right absolute offset and tokens");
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
    forward(decode, tail);
    const auto token = receive(tail, kBoundaryRows, "tail's sampled token");
    require(token.frame.request_id == request_id && token.frame.pos0 == last && token.frame.n_tensors == 0 &&
            token.frame.next_token == std::vector<int32_t>{sample}, "tail samples from the full, correct history");
    forward(token, head);

    const auto delta = recv_json(head.data, "delta");
    require(delta.value("type", "") == std::string("delta") && delta.value("request_id", "") == request &&
            delta.value("token", -1) == sample, "head reports the tail's single delta");
    const auto done = recv_json(head.data, "done");
    require(done.value("type", "") == std::string("done") && done.value("request_id", "") == request &&
            done.value("tokens", std::vector<int32_t>{}) == std::vector<int32_t>{sample}, "head reports done");
    const auto end = receive(head, kBoundaryEnd, "terminal boundary frame");
    require(end.frame.request_id == request_id, "end closes the same ring request");
    forward(end, tail);
    head.stop();
    tail.stop();
    const int expected_restores = prefix_enabled ? 1 : 0;
    require(head_history.restores == expected_restores && tail_history.restores == expected_restores,
            "each stage tries exactly the requested number of prefix restores");
    require(head_history.resident == prompt && tail_history.resident == prompt, "both stages finish the full history");
    std::fprintf(stderr, "  ok: first offset %lld on both stages, sample %d, done + end\n",
                 static_cast<long long>(first), sample);
}

} // namespace

int main() {
    run_ring(true);
    run_ring(true, false, 1);
    run_ring(true, false, 0);
    run_ring(false);
    run_ring(false, false, 2, /*prefix_enabled=*/false);
    run_ring(true, /*cancel=*/true);
}
