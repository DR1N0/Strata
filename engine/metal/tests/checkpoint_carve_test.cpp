// Copyright (c) 2026 the Strata contributors (MIT).
#include "../src/engine/checkpoint_carve.h"

#include <array>
#include <cstdio>
#include <cstdlib>

using strata::core::ConversationCheckpoint;
using strata::metal_engine::CheckpointCarve;
using strata::metal_engine::CheckpointRange;

namespace {
struct Buffer { void* ptr; size_t bytes; };

void require(bool ok, const char* message) {
    if (!ok) { std::fprintf(stderr, "FAIL: %s\n", message); std::exit(1); }
}

struct WindowState {
    std::array<uint32_t, 4> gdn{0x3f800000, 0x40000000, 0x40400000, 0x40800000};
    std::array<uint32_t, 4> conv{0x41000000, 0x41800000, 0x42000000, 0x42800000};
    std::array<uint32_t, 4> alternate{1, 2, 3, 4};
    std::array<std::array<uint32_t, 4>, 3> tail{{{1, 2, 3, 4}, {11, 12, 13, 14}, {21, 22, 23, 24}}};
    std::array<uint32_t, 3> dead{101, 102, 103};
    std::array<uint32_t, 2> ple{201, 202};
    uint32_t kv_canary = 0xfeed0123;
    bool operator==(const WindowState&) const = default;
};

struct Views {
    std::array<Buffer, 4> gdn, conv;
    std::array<Buffer, 3> tail, dead;
    Buffer ple;

    explicit Views(WindowState& w) : ple{w.ple.data(), sizeof(w.ple)} {
        for (size_t i = 0; i < gdn.size(); ++i) {
            gdn[i] = {&w.gdn[i], 4};
            conv[i] = {&w.conv[i], 4};
        }
        for (size_t i = 0; i < tail.size(); ++i) {
            tail[i] = {w.tail[i].data(), 16};
            dead[i] = {&w.dead[i], 4};
        }
    }

    CheckpointCarve<Buffer> carve(CheckpointRange g, CheckpointRange q, bool has_ple = true) const {
        return {gdn, conv, tail, dead, ple, g, q, 4, 4, 12, 16, 4, has_ple ? 8u : 0u};
    }
};

uint32_t word(const std::vector<uint8_t>& b, size_t i) {
    uint32_t value;
    std::memcpy(&value, b.data() + i * 4, 4);
    return value;
}

void round_trip(CheckpointRange g, CheckpointRange q, bool has_ple = true) {
    WindowState original, target;
    target.gdn.fill(0);
    target.conv.fill(0);
    for (auto& row : target.tail) row.fill(0xabababab);
    target.dead.fill(0);
    target.ple.fill(0);
    const WindowState untouched = target;
    const Views src(original), dst(target);
    ConversationCheckpoint image;
    image.ids = {7, 8, 9};
    image.dev_tag = 123;
    std::string err;
    size_t scrubbed = 0, affected = 0;
    unsigned folds = 0;
    require(src.carve(g, q, has_ple).save(image, [&] { ++folds; }, 0, scrubbed, err), "save carve");
    require(folds == 1 && scrubbed == 0 && image.dev_tag == 0 && image.ids == std::vector<int32_t>{7, 8, 9},
            "save folds once and keeps token metadata, not obsolete device tag");
    require(image.gdn.size() == (size_t) g.count * 8 && image.ple.size() == (has_ple ? 8u : 0u) &&
            image.tails.size() == (size_t) q.count * 12 && image.dead.size() == (size_t) q.count * 4 &&
            image.block_pos == std::vector<uint8_t>((size_t) q.count * 4, 0), "compact native payload sizes");
    for (int64_t j = 0; j < g.count; ++j)
        require(word(image.gdn, 2*j) == original.gdn[g.first+j] && word(image.gdn, 2*j+1) == original.conv[g.first+j],
                "checkpoint uses global GDN source ordinal and local image row");
    for (int64_t j = 0; j < q.count; ++j) {
        require(word(image.dead, j) == original.dead[q.first+j], "checkpoint uses global QSA source ordinal");
        for (size_t row = 0; row < 3; ++row)
            require(word(image.tails, 3*j+row) == original.tail[q.first+j][row], "three canonical raw tail rows");
    }
    require(dst.carve(g, q, has_ple).restore(image, 0, scrubbed, affected, err), "restore carve");
    WindowState expected = untouched;
    for (int64_t i = g.first; i < g.first + g.count; ++i) {
        expected.gdn[i] = original.gdn[i];
        expected.conv[i] = original.conv[i];
    }
    for (int64_t i = q.first; i < q.first + q.count; ++i) {
        expected.tail[i] = {original.tail[i][0], original.tail[i][1], original.tail[i][2], 0};
        expected.dead[i] = original.dead[i];
    }
    if (has_ple) expected.ple = original.ple;
    require(target == expected && scrubbed == 0 && affected == 0,
            "restore leaves unowned layers, other parity and positional KV untouched");
}

void rejects_before_writing() {
    WindowState original, target;
    target.gdn.fill(0);
    target.ple.fill(0);
    const auto untouched = target;
    const Views src(original);
    Views dst(target);
    ConversationCheckpoint image;
    std::string err;
    size_t scrubbed = 0, affected = 0;
    constexpr CheckpointRange g{1, 3}, q{1, 2};
    const auto valid = src.carve(g, q);
    require(valid.save(image, [] {}, 0, scrubbed, err), "prepare original checkpoint");
    for (auto field : {&ConversationCheckpoint::gdn, &ConversationCheckpoint::ple, &ConversationCheckpoint::tails,
                       &ConversationCheckpoint::dead, &ConversationCheckpoint::block_pos}) {
        auto bad = image;
        (bad.*field).pop_back();
        require(!dst.carve(g, q).restore(bad, 0, scrubbed, affected, err) && target == untouched,
                "bad payload is rejected before any write");
    }
    require(!dst.carve({-1, 3}, q).restore(image, 0, scrubbed, affected, err) && target == untouched,
            "negative ordinal is rejected before any write");
    require(!dst.carve(g, {2, 2}).restore(image, 0, scrubbed, affected, err) && target == untouched,
            "out-of-window range is rejected before any write");
    dst.dead[2].bytes = 3;
    require(!dst.carve(g, q).restore(image, 0, scrubbed, affected, err) && target == untouched,
            "short late buffer is rejected before any write");
    dst.dead[2].ptr = nullptr;
    dst.dead[2].bytes = 4;
    unsigned folds = 0;
    const auto prior = image.gdn;
    require(!dst.carve(g, q).save(image, [&] { ++folds; }, 0, scrubbed, err) && folds == 0 && image.gdn == prior,
            "missing late buffer is rejected before fold or image mutation");
}

void legacy_tail_and_scrub() {
    WindowState original, target;
    original.gdn[3] = 0x7f800000; // infinity
    const Views src(original), dst(target);
    ConversationCheckpoint image;
    std::string err;
    size_t scrubbed = 0, affected = 0;
    constexpr CheckpointRange g{3, 1}, q{2, 1};
    require(src.carve(g, q).save(image, [] {}, 0, scrubbed, err) && scrubbed == 1 && word(image.gdn, 0) == 0 &&
            original.gdn[3] == 0x7f800000, "save scrubs its image without touching the live layer");
    const uint32_t nan = 0x7fc00000;
    std::memcpy(image.gdn.data() + 4, &nan, 4);
    image.tails.resize(sizeof(original.tail[2]));
    std::memcpy(image.tails.data(), original.tail[2].data(), image.tails.size());
    target.tail[2].fill(0);
    require(dst.carve(g, q).restore(image, 0, scrubbed, affected, err) && scrubbed == 1 && affected == 1 &&
            target.gdn[3] == 0 && target.conv[3] == 0 && target.tail[2] == original.tail[2],
            "restore scrubs GDN and accepts the legacy four-row tail for the same carve");
}
} // namespace

int main() {
    round_trip({0, 4}, {0, 3});
    round_trip({0, 2}, {0, 1});
    round_trip({2, 2}, {1, 2});
    round_trip({4, 0}, {3, 0}, false);
    round_trip({1, 1}, {2, 0});
    rejects_before_writing();
    legacy_tail_and_scrub();
    std::puts("Metal checkpoint carve: full, head, tail, empty, rejection and legacy cases passed");
}
