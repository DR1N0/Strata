// Copyright (c) 2026 the Strata contributors (MIT).
// CPU-only policy test; no CUDA, Metal, weights or socket peers are required.
// From the repo root: clang++ -std=c++20 -I engine/include -I engine/src/program
//     tools/test_stage_snapshot_cache.cpp -o /tmp/test_stage_snapshot_cache
#include "stage_snapshot_cache.hpp"

#include <cstdio>
#include <cstdlib>

using strata::core::SavedConversation;
using strata::program::StageSnapshotCache;
using strata::program::StageSnapshotKey;

namespace {
void check(bool value, const char* message) {
    if (!value) { std::fprintf(stderr, "FAIL: %s\n", message); std::exit(1); }
}
SavedConversation image(int32_t first, size_t extra = 0) {
    SavedConversation s;
    s.live.ids = {first, first + 1};
    s.live.gdn.resize(extra);
    return s;
}
} // namespace

int main() {
    const StageSnapshotKey a{1, "head-one", "frontend-one"}, b{2, "head-one", "frontend-one"},
                           c{3, "head-one", "frontend-one"};
    const auto bytes = image(1).bytes();
    StageSnapshotCache cache(bytes * 3);
    auto pending = cache.prepare(a, image(1));
    check(pending && cache.prefix(a, {1, 2, 3}) == 0 && !cache.can_capture(bytes), "pending is private and unique");
    pending = {};
    check(cache.can_capture(bytes * 3) && cache.resident_bytes() == 0, "cancellation releases pending capacity");

    auto publish = [&](const StageSnapshotKey& key, int32_t first) {
        auto x = cache.prepare(key, image(first));
        check((bool) x, "fits stage budget");
        x();
        x(); // must not replay publication or corrupt the accounting
    };
    publish(a, 1);
    publish(b, 5);
    check(cache.prefix(a, {1, 2, 3}) == 2 && cache.prefix(b, {5, 6, 8}) == 2, "A survives B");
    check(cache.exact(a, {1, 2}) != nullptr && !cache.exact(a, {1}) && !cache.exact(a, {1, 2, 3}) &&
          cache.prefix(a, {1, 2}) == 0 && cache.prefix(a, {1, 9, 3}) == 0, "restore is exact, with a final verifier token");
    check(cache.prefix({1, "head-two", "frontend-one"}, {1, 2, 3}) == 0 &&
          cache.prefix({1, "head-one", "frontend-two"}, {1, 2, 3}) == 0 &&
          cache.prefix({9, "head-one", "frontend-one"}, {1, 2, 3}) == 0, "instances and session partition images");
    check(cache.resident_bytes() == 2 * bytes && !cache.can_capture(bytes + 1) &&
          !cache.prepare(c, image(9, bytes)), "estimates and actual bytes both fit the remaining budget");
    auto abort_third = cache.prepare(c, image(9));
    check(abort_third && cache.exact(a, {1, 2}) && !cache.exact(c, {9, 10}), "pending third session does not evict");
    abort_third = {};
    check(cache.exact(a, {1, 2}) && cache.resident_bytes() == 2 * bytes, "abort retains both published images");
    publish(a, 11);
    check(!cache.exact(a, {1, 2}) && cache.exact(a, {11, 12}) && cache.exact(b, {5, 6}), "replace the older same key");
    publish(c, 9);
    check(!cache.exact(b, {5, 6}) && cache.exact(a, {11, 12}) && cache.exact(c, {9, 10}), "evict only on publish");
    check(cache.resident_bytes() == 2 * bytes, "publish transfers rather than duplicates the charge");
    StageSnapshotCache off(0);
    check(!off.can_capture(1) && !off.prepare(a, image(1)), "zero budget never captures");
    std::puts("stage snapshot cache: matching, two-session retention, publication and budget passed");
}
