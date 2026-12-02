// Copyright (c) 2026 the Strata contributors (MIT).
#include "../src/engine/prompt_handoff.h"

#include <cstdio>

using strata::metal_engine::PromptHandoff;

int main() {
    const float rows[] = {11, 12, 21, 22, 31, 32};
    const PromptHandoff cold{rows, 0, 3}, suffix{rows, 4000, 3}, single{rows, 9, 1};
    if (cold.slice(0, 3, 2) != rows || cold.slice(2, 1, 2) != rows + 4 ||
        suffix.slice(4000, 1, 2) != rows || suffix.slice(4001, 2, 2) != rows + 2 ||
        suffix.slice(4002, 1, 2) != rows + 4 || single.slice(9, 1, 2) != rows ||
        suffix.slice(3999, 1, 2) || suffix.slice(4002, 2, 2) || suffix.slice(4003, 1, 2) ||
        suffix.slice(4000, 0, 2) || suffix.slice(4000, 1, 0) ||
        suffix.slice(4000, 1, std::numeric_limits<size_t>::max()) || PromptHandoff{}.slice(0, 1, 2)) {
        std::fputs("unexpected compact prompt handoff slice\n", stderr);
        return 1;
    }
    std::puts("compact prompt handoff: cold, resumed, single row and invalid ranges passed");
}
