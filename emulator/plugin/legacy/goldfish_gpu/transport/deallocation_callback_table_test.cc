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

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <limits>
#include <memory>
#include <thread>
#include <utility>
#include <vector>

#include "absl/base/thread_annotations.h"
#include "absl/synchronization/mutex.h"
#include "absl/synchronization/notification.h"
#include "absl/time/time.h"

namespace goldfish::legacy {
namespace {

TEST(DeallocationCallbackTableTest, RunsOnceInOrderAndIgnoresNullCallbacks) {
    DeallocationCallbackTable table;
    table.Register(nullptr, 0x1000, nullptr);
    EXPECT_EQ(table.PendingGpaCount(), 0U);

    struct Record {
        std::vector<std::pair<int, uint64_t>> calls;
    } rec;

    struct Ctx {
        Record* rec;
        int id;
    };
    Ctx c1{&rec, 1};
    Ctx c2{&rec, 2};

    table.Register(&c1, 0x2000, [](void* ctx, uint64_t gpa) {
        auto* c = static_cast<Ctx*>(ctx);
        c->rec->calls.emplace_back(c->id, gpa);
    });
    table.Register(&c2, 0x2000, [](void* ctx, uint64_t gpa) {
        auto* c = static_cast<Ctx*>(ctx);
        c->rec->calls.emplace_back(c->id, gpa);
    });
    EXPECT_EQ(table.PendingGpaCount(), 1U);

    table.Run(0x3000);
    EXPECT_TRUE(rec.calls.empty());
    EXPECT_EQ(table.PendingGpaCount(), 1U);

    table.Run(0x2000);
    ASSERT_EQ(rec.calls.size(), 2U);
    EXPECT_EQ(rec.calls[0], std::make_pair(1, uint64_t{0x2000}));
    EXPECT_EQ(rec.calls[1], std::make_pair(2, uint64_t{0x2000}));
    EXPECT_EQ(table.PendingGpaCount(), 0U);

    // One-shot: second Run is a no-op.
    table.Run(0x2000);
    EXPECT_EQ(rec.calls.size(), 2U);
}

TEST(DeallocationCallbackTableTest, DropsLockBeforeInvokingAllowingReentrancyAndNoLockCycle) {
    struct Shared {
        DeallocationCallbackTable table;
        absl::Mutex bql_mu;
        int outer_calls = 0;
        int inner_calls = 0;
        int bql_acquisitions ABSL_GUARDED_BY(bql_mu) = 0;
    } shared;

    absl::Notification done;
    std::thread worker([&]() {
        // Path A (vCPU MMIO): hold bql_mu -> acquire table.mu_ inside RunInRange.
        {
            absl::MutexLock bql_lock(&shared.bql_mu);
            shared.table.RunInRange(0x1000, 0x1000);
        }

        shared.table.Register(&shared, 0x4000, [](void* ctx, uint64_t) {
            auto* s = static_cast<Shared*>(ctx);
            ++s->outer_calls;
            // Re-entering Register/Run while table.mu_ were still held would
            // self-deadlock.
            s->table.Register(s, 0x5000, [](void* inner_ctx, uint64_t) {
                ++static_cast<Shared*>(inner_ctx)->inner_calls;
            });
            s->table.Run(0x5000);
            // Path B (RenderThread): Run() -> callback acquires bql_mu. If
            // table.mu_ were still held across callback execution, Abseil's
            // deadlock detector and TSAN would flag a cycle against Path A.
            absl::MutexLock bql_lock(&s->bql_mu);
            ++s->bql_acquisitions;
        });
        shared.table.Run(0x4000);
        done.Notify();
    });

    ASSERT_TRUE(done.WaitForNotificationWithTimeout(absl::Seconds(5)));
    worker.join();
    EXPECT_EQ(shared.outer_calls, 1);
    EXPECT_EQ(shared.inner_calls, 1);
    {
        absl::MutexLock bql_lock(&shared.bql_mu);
        EXPECT_EQ(shared.bql_acquisitions, 1);
    }
}

TEST(DeallocationCallbackTableTest, RunInRangeFiltersBoundsAndHandlesOverflow) {
    DeallocationCallbackTable table;
    std::vector<uint64_t> fired;
    auto record = [](void* ctx, uint64_t gpa) {
        static_cast<std::vector<uint64_t>*>(ctx)->push_back(gpa);
    };

    table.Register(&fired, 0x0FFF, record);
    table.Register(&fired, 0x1000, record);
    table.Register(&fired, 0x1800, record);
    table.Register(&fired, 0x1FFF, record);
    table.Register(&fired, 0x2000, record);
    table.Register(&fired, std::numeric_limits<uint64_t>::max(), record);

    // Zero size is a no-op.
    table.RunInRange(0x1000, 0);
    EXPECT_TRUE(fired.empty());

    // Half-open [0x1000, 0x2000) fires 0x1000, 0x1800, 0x1FFF in ascending order.
    table.RunInRange(0x1000, 0x1000);
    ASSERT_EQ(fired, (std::vector<uint64_t>{0x1000, 0x1800, 0x1FFF}));
    EXPECT_EQ(table.PendingGpaCount(), 3U);

    // Overflowing [UINT64_MAX - 16, +64) saturates cleanly and fires UINT64_MAX.
    fired.clear();
    table.RunInRange(std::numeric_limits<uint64_t>::max() - 16ULL, 64ULL);
    ASSERT_EQ(fired, (std::vector<uint64_t>{std::numeric_limits<uint64_t>::max()}));
    EXPECT_EQ(table.PendingGpaCount(), 2U);

    // Drain fires remaining entries (0x0FFF, 0x2000) in ascending order.
    fired.clear();
    table.Drain();
    ASSERT_EQ(fired, (std::vector<uint64_t>{0x0FFF, 0x2000}));
    EXPECT_EQ(table.PendingGpaCount(), 0U);
}

TEST(DeallocationCallbackTableTest, ConcurrentRunAndRunInRangeExecuteHeapContextsExactlyOnce) {
    DeallocationCallbackTable table;
    constexpr int kCount = 256;
    std::atomic<int> total_calls{0};

    struct HeapCtx {
        std::atomic<int>* total;
        int value;
    };

    for (int i = 0; i < kCount; ++i) {
        auto* ctx = new HeapCtx{&total_calls, 1};
        table.Register(ctx, static_cast<uint64_t>(0x10000 + i * 0x1000), [](void* raw, uint64_t) {
            std::unique_ptr<HeapCtx> owned(static_cast<HeapCtx*>(raw));
            owned->total->fetch_add(owned->value, std::memory_order_relaxed);
        });
    }

    std::atomic<bool> start{false};
    std::thread render_thread([&]() {
        while (!start.load(std::memory_order_acquire)) {
        }
        for (int i = 0; i < kCount; ++i) {
            table.Run(static_cast<uint64_t>(0x10000 + i * 0x1000));
        }
    });
    std::thread vcpu_thread([&]() {
        while (!start.load(std::memory_order_acquire)) {
        }
        for (int i = 0; i < kCount; i += 4) {
            table.RunInRange(static_cast<uint64_t>(0x10000 + i * 0x1000), 4 * 0x1000ULL);
        }
    });

    start.store(true, std::memory_order_release);
    render_thread.join();
    vcpu_thread.join();

    EXPECT_EQ(total_calls.load(std::memory_order_relaxed), kCount);
    EXPECT_EQ(table.PendingGpaCount(), 0U);
}

}  // namespace
}  // namespace goldfish::legacy
