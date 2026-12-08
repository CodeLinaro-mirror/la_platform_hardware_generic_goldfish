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

// Compiled as C11 against the real QEMU `ResetType`, like the QOM shims that use the policy.
// QEMU requires qemu/osdep.h to be the first include.

// clang-format off
#include "qemu/osdep.h"

#include <stdio.h>

#include "goldfish/legacy/common/c/reset_policy.h"
// clang-format on

static int g_failures = 0;

#define EXPECT_EQ_BOOL(expected, actual, what)                                           \
    do {                                                                                 \
        const bool e_ = (expected);                                                      \
        const bool a_ = (actual);                                                        \
        if (e_ != a_) {                                                                  \
            fprintf(stderr, "FAIL %s: expected %d, got %d\n", (what), (int)e_, (int)a_); \
            ++g_failures;                                                                \
        } else {                                                                         \
            fprintf(stderr, "PASS %s\n", (what));                                        \
        }                                                                                \
    } while (0)

int main(void) {
    // S3 wakeup: the guest drivers do not re-initialize, so device state must survive.
    EXPECT_EQ_BOOL(true, goldfish_reset_keeps_guest_state(RESET_TYPE_WAKEUP), "wakeup keeps");
    // Power-on, `adb reboot` and system_reset: the guest re-probes, so state must be wiped.
    EXPECT_EQ_BOOL(false, goldfish_reset_keeps_guest_state(RESET_TYPE_COLD), "cold wipes");
    // Snapshot load: the vmstate load that follows replaces the state.
    EXPECT_EQ_BOOL(false, goldfish_reset_keeps_guest_state(RESET_TYPE_SNAPSHOT_LOAD),
                   "snapshot load wipes");
    return g_failures == 0 ? 0 : 1;
}
