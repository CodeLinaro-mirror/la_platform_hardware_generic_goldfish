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

// Include after "qemu/osdep.h" in C11 QOM shims.
#include <stdbool.h>

#include "hw/core/resettable.h"

/**
 * @brief Returns true when a `ResettableClass::phases.hold` reset of @p type must keep the
 * guest-visible state of a goldfish device.
 *
 * On x86 the guest enters ACPI S3 (`PM: suspend entry (deep)`) whenever Android autosuspends
 * with the screen off. On wakeup `pc_machine_wakeup()` resets every device with
 * `RESET_TYPE_WAKEUP`. The guest kernel goldfish drivers (`goldfish_pipe`, `goldfish_sync`,
 * `goldfish_address_space`, `goldfish_events`, `goldfish_battery`) have no PM resume hooks, so
 * they never re-program a device after S3. If the device drops its state on that reset, every
 * open pipe, sync timeline, address-space block or IRQ enable is gone while the guest still uses
 * it: graphics and adb pipes fail ("command on unknown pipe"), surfaceflinger dies and the device
 * goes offline. A wakeup reset must therefore leave that state alone. Cold resets (boot, guest
 * reboot) and snapshot-load resets still wipe it.
 */
static inline bool goldfish_reset_keeps_guest_state(ResetType type) {
    return type == RESET_TYPE_WAKEUP;
}
