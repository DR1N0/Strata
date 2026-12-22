// Copyright (c) 2026 the Strata contributors (MIT).
#pragma once

#include "strata/core/conversation_cache.hpp"

#include <cstddef>
#include <cstring>
#include <limits>
#include <span>
#include <string>

namespace strata::metal_engine {

struct CheckpointRange {
    int64_t first, count;
};

// A view of the selected Window sequence set. Each Buffer exposes host-visible ptr and bytes.
// Window vectors use global ordinals; checkpoint vectors contain only the selected session's rows.
template<class Buffer>
struct CheckpointCarve {
    std::span<const Buffer> state, history, tail, dead;
    const Buffer& ple;
    CheckpointRange gdn, qsa;
    size_t state_bytes, history_bytes, tail_bytes, window_tail_bytes, dead_bytes, ple_bytes;

    // `tail_off_bytes`: the active block's byte offset inside the (now 32-row) indexer tail ring - rows
    // 0..2 are only the right slice while the ring is <= 4 rows; a wider ring (speculative drafting)
    // rotates, so the caller passes the live offset (e.g. `(c.ids.size() & 28u) * 4 * G_ID`).
    template<class Fold>
    bool save(core::ConversationCheckpoint& c, Fold fold, size_t tail_off_bytes, size_t& scrubbed, std::string& err) const {
        if (!valid(err)) return false;
        fold(); // Complete the pending commit before copying the selected state.
        const size_t stride = state_bytes + history_bytes;
        c.gdn.resize((size_t) gdn.count * stride);
        c.dev_tag = 0;
        scrubbed = 0;
        for (size_t j = 0; j < (size_t) gdn.count; ++j) {
            const size_t i = (size_t) gdn.first + j;
            auto* bytes = c.gdn.data() + j * stride;
            std::memcpy(bytes, state[i].ptr, state_bytes);
            std::memcpy(bytes + state_bytes, history[i].ptr, history_bytes);
            scrubbed += scrub(bytes, stride);
        }
        c.ple.resize(ple_bytes);
        if (ple_bytes) std::memcpy(c.ple.data(), ple.ptr, ple_bytes);
        c.tails.resize((size_t) qsa.count * tail_bytes);
        c.dead.resize((size_t) qsa.count * dead_bytes);
        for (size_t j = 0; j < (size_t) qsa.count; ++j) {
            const size_t i = (size_t) qsa.first + j;
            std::memcpy(c.tails.data() + j * tail_bytes, (const uint8_t*) tail[i].ptr + tail_off_bytes, tail_bytes);
            std::memcpy(c.dead.data() + j * dead_bytes, dead[i].ptr, dead_bytes);
        }
        c.block_pos.assign((size_t) qsa.count * sizeof(int32_t), 0);
        return true;
    }

    bool restore(const core::ConversationCheckpoint& c, size_t tail_off_bytes, size_t& scrubbed, size_t& affected,
                 std::string& err) const {
        if (!valid(err)) return false;
        const size_t stride = state_bytes + history_bytes;
        const size_t nq = (size_t) qsa.count;
        const bool legacy_tail = c.tails.size() == nq * window_tail_bytes;
        if (c.gdn.size() != (size_t) gdn.count * stride || c.ple.size() != ple_bytes ||
            (c.tails.size() != nq * tail_bytes && !legacy_tail) || c.dead.size() != nq * dead_bytes ||
            c.block_pos.size() != nq * sizeof(int32_t)) {
            err = "metal window: checkpoint sizes do not match the session carve";
            return false;
        }
        scrubbed = affected = 0;
        for (size_t j = 0; j < (size_t) gdn.count; ++j) {
            const size_t i = (size_t) gdn.first + j;
            const auto* bytes = c.gdn.data() + j * stride;
            std::memcpy(state[i].ptr, bytes, state_bytes);
            std::memcpy(history[i].ptr, bytes + state_bytes, history_bytes);
            const size_t n = scrub(state[i].ptr, state_bytes) + scrub(history[i].ptr, history_bytes);
            scrubbed += n;
            affected += n != 0;
        }
        if (ple_bytes) std::memcpy(ple.ptr, c.ple.data(), ple_bytes);
        const size_t copy_tail = legacy_tail ? window_tail_bytes : tail_bytes;
        const size_t off = legacy_tail ? 0 : tail_off_bytes;   // a legacy image predates the ring rotation: it is the whole buffer, at offset 0
        for (size_t j = 0; j < nq; ++j) {
            const size_t i = (size_t) qsa.first + j;
            std::memset(tail[i].ptr, 0, window_tail_bytes);
            std::memcpy((uint8_t*) tail[i].ptr + off, c.tails.data() + j * copy_tail, copy_tail);
            std::memcpy(dead[i].ptr, c.dead.data() + j * dead_bytes, dead_bytes);
        }
        return true;
    }

private:
    static bool covers(const Buffer& b, size_t bytes) { return !bytes || (b.ptr && b.bytes >= bytes); }

    static bool covers(std::span<const Buffer> buffers, CheckpointRange range, size_t bytes) {
        if (range.first < 0 || range.count < 0 || (uint64_t) range.first > buffers.size() ||
            (uint64_t) range.count > buffers.size() - (size_t) range.first) return false;
        for (size_t j = 0; j < (size_t) range.count; ++j)
            if (!covers(buffers[(size_t) range.first + j], bytes)) return false;
        return true;
    }

    bool valid(std::string& err) const {
        constexpr size_t limit = std::numeric_limits<size_t>::max();
        if (state_bytes && history_bytes && state_bytes % 4 == 0 && history_bytes % 4 == 0 &&
            state_bytes <= limit - history_bytes && tail_bytes && tail_bytes <= window_tail_bytes && dead_bytes &&
            covers(state, gdn, state_bytes) && covers(history, gdn, history_bytes) &&
            covers(tail, qsa, window_tail_bytes) && covers(dead, qsa, dead_bytes) && covers(ple, ple_bytes) &&
            (uint64_t) gdn.count <= limit / (state_bytes + history_bytes) &&
            (uint64_t) qsa.count <= limit / window_tail_bytes && (uint64_t) qsa.count <= limit / dead_bytes &&
            (uint64_t) qsa.count <= limit / sizeof(int32_t)) return true;
        err = "metal window: invalid checkpoint layer carve or buffer";
        return false;
    }

    static size_t scrub(void* data, size_t size) {
        auto* bytes = static_cast<uint8_t*>(data);
        size_t count = 0;
        for (size_t i = 0; i < size; i += sizeof(uint32_t)) {
            uint32_t word;
            std::memcpy(&word, bytes + i, sizeof word);
            if ((word & 0x7f800000u) == 0x7f800000u) {
                std::memset(bytes + i, 0, sizeof word);
                ++count;
            }
        }
        return count;
    }
};

} // namespace strata::metal_engine
