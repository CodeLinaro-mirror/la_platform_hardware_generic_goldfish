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

#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <vector>

#include "absl/base/thread_annotations.h"
#include "absl/synchronization/mutex.h"

namespace goldfish::legacy {

/// Thread-safe registry of one-shot `goldfish_address_space` GPA deallocation
/// callbacks registered by gfxstream (`VkDecoderGlobalState`).
///
/// Lock order: `mu_` is a leaf lock. Every `Run*` / `Drain` method moves the
/// matching entries out of `by_gpa_` and releases `mu_` before invoking any
/// callback so that:
/// 1. Render threads invoking `Run(gpa)` -> `unmap_user_memory` (which acquires
///    the QEMU BQL) never invert lock order against vCPU MMIO threads holding
///    the BQL while calling `RunInRange(gpa, size)` or `Drain()`.
/// 2. Callbacks that re-enter `Register` / `Run` cannot self-deadlock.
class DeallocationCallbackTable {
  public:
    /// C callback signature matching `address_space_device_deallocation_callback_t`.
    using Callback = void (*)(void* context, uint64_t gpa);

    DeallocationCallbackTable() = default;
    ~DeallocationCallbackTable() = default;

    DeallocationCallbackTable(const DeallocationCallbackTable&) = delete;
    DeallocationCallbackTable& operator=(const DeallocationCallbackTable&) = delete;

    /// Registers `callback(context, gpa)` to run once when `gpa` is deallocated
    /// or drained. Null `callback` pointers are ignored; `context` may be null.
    void Register(void* context, uint64_t gpa, Callback callback) ABSL_LOCKS_EXCLUDED(mu_);

    /// Pops and invokes all callbacks registered at `gpa` in registration order
    /// after releasing `mu_`. Subsequent calls for `gpa` are no-ops unless new
    /// callbacks are registered.
    void Run(uint64_t gpa) ABSL_LOCKS_EXCLUDED(mu_);

    /// Pops and invokes all callbacks registered at GPAs in `[gpa, gpa + size)`
    /// (saturating at `UINT64_MAX` on arithmetic overflow) in ascending GPA
    /// order after releasing `mu_`. No-op when `size == 0`.
    void RunInRange(uint64_t gpa, uint64_t size) ABSL_LOCKS_EXCLUDED(mu_);

    /// Pops and invokes all remaining callbacks in ascending GPA order after
    /// releasing `mu_`. Used on device reset, snapshot pre-load, and teardown
    /// so heap-allocated callback contexts never leak.
    void Drain() ABSL_LOCKS_EXCLUDED(mu_);

    /// Returns the number of distinct GPAs with pending callbacks.
    size_t PendingGpaCount() const ABSL_LOCKS_EXCLUDED(mu_);

  private:
    struct Entry {
        void* context = nullptr;      ///< Caller-supplied opaque pointer passed to `callback`.
        Callback callback = nullptr;  ///< Non-null one-shot callback function.
    };

    struct ReadyBatch {
        uint64_t gpa = 0;  ///< Guest physical address for which `entries` were registered.
        std::vector<Entry> entries;  ///< Callbacks popped for `gpa`.
    };

    static void InvokeBatches(const std::vector<ReadyBatch>& batches);

    mutable absl::Mutex mu_;
    std::map<uint64_t, std::vector<Entry>> by_gpa_ ABSL_GUARDED_BY(mu_);
};

}  // namespace goldfish::legacy
