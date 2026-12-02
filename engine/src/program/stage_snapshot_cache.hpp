// Copyright (c) 2026 the Strata contributors (MIT).
#pragma once

#include "strata/core/conversation_cache.hpp"

#include <array>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>

namespace strata::program {

struct StageSnapshotKey {
    uint64_t session_id = 0;
    std::string origin;
    std::string frontend; // checked by the head; empty at the tail
    bool operator==(const StageSnapshotKey&) const = default;
};

// One serial worker; pending and resident image storage share the same budget. A pending
// closure is owned by the worker loop and must not outlive this cache.
class StageSnapshotCache {
public:
    explicit StageSnapshotCache(size_t budget) : budget_(budget) {}
    StageSnapshotCache(const StageSnapshotCache&) = delete;
    StageSnapshotCache& operator=(const StageSnapshotCache&) = delete;

    bool can_capture(size_t estimate) const {
        return estimate != 0 && pending_.expired() && estimate <= budget_ - resident_;
    }

    std::function<void()> prepare(StageSnapshotKey key, core::SavedConversation image) {
        const size_t bytes = image.bytes();
        if (key.origin.empty() || image.live.ids.empty() || !can_capture(bytes)) return {};
        auto pending = std::make_shared<Entry>(Entry{std::move(key), std::move(image), bytes});
        std::function<void()> commit = [this, pending]() mutable {
            if (!pending || pending_.lock() != pending) return;
            // Most recently published image first. Replace the same conversation or evict
            // the older one only on publication; a cancelled request changes neither.
            if (entries_[0] && entries_[0]->key != pending->key) entries_[1] = std::move(entries_[0]);
            entries_[0] = std::move(*pending);
            pending_.reset();
            pending.reset();
            resident_ = entries_[0]->bytes + (entries_[1] ? entries_[1]->bytes : 0);
        };
        pending_ = pending;
        return commit;
    }

    int64_t prefix(const StageSnapshotKey& key, const std::vector<int32_t>& prompt) const {
        int64_t n = 0;
        for (const auto& entry : entries_)
            if (entry && entry->key == key) n = std::max(n, core::conversation_prefix(entry->image.live, prompt, {}));
        return n;
    }

    const core::SavedConversation* exact(const StageSnapshotKey& key, const std::vector<int32_t>& ids) const {
        for (const auto& entry : entries_)
            if (entry && entry->key == key && entry->image.live.ids == ids) return &entry->image;
        return nullptr;
    }

    size_t resident_bytes() const { return resident_; }

private:
    struct Entry { StageSnapshotKey key; core::SavedConversation image; size_t bytes; };
    const size_t budget_;
    size_t resident_ = 0;
    std::weak_ptr<Entry> pending_;
    std::array<std::optional<Entry>, 2> entries_;
};

} // namespace strata::program
