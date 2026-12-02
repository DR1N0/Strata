// Copyright (c) 2026 the Strata contributors (MIT).
#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>

namespace strata::metal_engine {

// A compact run of residual rows. The model still sees absolute positions; only addressing
// the incoming host buffer is relative to the beginning of this particular handoff.
struct PromptHandoff {
    const float* data = nullptr;
    int64_t first = 0;
    int64_t rows = 0;

    const float* slice(int64_t pos, int64_t count, size_t width) const {
        if (!data || first < 0 || rows <= 0 || pos < first || count <= 0 || width == 0) return nullptr;
        const int64_t offset = pos - first;
        if (offset >= rows || count > rows - offset) return nullptr;
        const auto limit = (size_t) std::numeric_limits<std::ptrdiff_t>::max() / sizeof(float);
        if ((uint64_t) rows > limit / width) return nullptr;
        return data + (size_t) offset * width;
    }
};

} // namespace strata::metal_engine
