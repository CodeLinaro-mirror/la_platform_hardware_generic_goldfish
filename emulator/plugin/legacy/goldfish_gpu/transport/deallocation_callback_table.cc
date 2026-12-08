// Copyright 2026 The Android Open Source Project
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
// http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "goldfish/legacy/goldfish_gpu/transport/deallocation_callback_table.h"

#include <limits>
#include <utility>

namespace goldfish::legacy {

void DeallocationCallbackTable::Register(void* context, uint64_t gpa, Callback callback) {
    if (callback == nullptr) {
        return;
    }
    absl::MutexLock lock(&mu_);
    by_gpa_[gpa].push_back(Entry{.context = context, .callback = callback});
}

void DeallocationCallbackTable::Run(uint64_t gpa) {
    std::vector<Entry> entries;
    {
        absl::MutexLock lock(&mu_);
        auto it = by_gpa_.find(gpa);
        if (it == by_gpa_.end()) {
            return;
        }
        entries = std::move(it->second);
        by_gpa_.erase(it);
    }
    for (const Entry& entry : entries) {
        if (entry.callback != nullptr) {
            entry.callback(entry.context, gpa);
        }
    }
}

void DeallocationCallbackTable::RunInRange(uint64_t gpa, uint64_t size) {
    if (size == 0ULL) {
        return;
    }
    const uint64_t last_gpa = (size - 1ULL > std::numeric_limits<uint64_t>::max() - gpa)
                                      ? std::numeric_limits<uint64_t>::max()
                                      : (gpa + (size - 1ULL));
    std::vector<ReadyBatch> batches;
    {
        absl::MutexLock lock(&mu_);
        auto it = by_gpa_.lower_bound(gpa);
        while (it != by_gpa_.end() && it->first <= last_gpa) {
            batches.push_back(ReadyBatch{.gpa = it->first, .entries = std::move(it->second)});
            it = by_gpa_.erase(it);
        }
    }
    InvokeBatches(batches);
}

void DeallocationCallbackTable::Drain() {
    std::vector<ReadyBatch> batches;
    {
        absl::MutexLock lock(&mu_);
        batches.reserve(by_gpa_.size());
        for (auto& [gpa, entries] : by_gpa_) {
            batches.push_back(ReadyBatch{.gpa = gpa, .entries = std::move(entries)});
        }
        by_gpa_.clear();
    }
    InvokeBatches(batches);
}

size_t DeallocationCallbackTable::PendingGpaCount() const {
    absl::MutexLock lock(&mu_);
    return by_gpa_.size();
}

void DeallocationCallbackTable::InvokeBatches(const std::vector<ReadyBatch>& batches) {
    for (const ReadyBatch& batch : batches) {
        for (const Entry& entry : batch.entries) {
            if (entry.callback != nullptr) {
                entry.callback(entry.context, batch.gpa);
            }
        }
    }
}

}  // namespace goldfish::legacy
