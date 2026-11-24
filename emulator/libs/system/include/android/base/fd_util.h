// Copyright (C) 2026 The Android Open Source Project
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

#include <cstdint>

#include "absl/status/status.h"

namespace android::base {

inline constexpr uint64_t kDefaultMinOpenFiles = 4096;

// Mark all file descriptors (except stdin, stdout, stderr) as close-on-exec.
// On Windows, this sets the HANDLE_FLAG_INHERIT to 0 for all CRT file descriptors.
void SetAllFdsCloexec();

// Raises the process soft open file descriptor limit (RLIMIT_NOFILE) to at
// least `min_open_files` (clamped to the hard limit `rlim_max` when finite).
// Returns OkStatus() without changes if the current soft limit already meets or
// exceeds `min_open_files`, or on platforms without RLIMIT_NOFILE (Windows).
absl::Status RaiseFileDescriptorLimit(uint64_t min_open_files = kDefaultMinOpenFiles);

}  // namespace android::base
