// Copyright 2026 The Android Open Source Project
//
// This software is licensed under the terms of the GNU General Public
// License version 2, as published by the Free Software Foundation, and
// may be copied, distributed, and modified under those terms.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.

#pragma once

#include <filesystem>

#include "absl/functional/function_ref.h"
#include "absl/status/status.h"

namespace goldfish::fsimage {

// Predicate invoked for each entry discovered in `src_dir` (receiving its
// resolved absolute source path and `symlink_status` file type). Returning
// false skips copying the entry (and skips descending into it if it is a
// directory).
using ShallowCopyFilter = absl::FunctionRef<bool(const std::filesystem::path& src_path,
                                                 std::filesystem::file_type type)>;

// Shallow-copies `src_dir` into an existing `dst_dir`:
// - Subdirectories are created in `dst_dir` and traversed recursively.
// - `.qcow2` files receive a stacked QCOW2 overlay in `dst_dir` backed by the
//   absolute path of the source `.qcow2` file.
// - `.img` files are skipped (existing `.qcow2` overlays reference their own
//   backing chain directly).
// - Other regular files are copied verbatim.
// - Non-regular, non-directory entries (such as symlinks) return
//   `InvalidArgumentError` unless excluded by `should_copy`.
absl::Status ShallowCopyDirectory(
        const std::filesystem::path& src_dir, const std::filesystem::path& dst_dir,
        ShallowCopyFilter should_copy = [](const std::filesystem::path&,
                                           std::filesystem::file_type) { return true; });

}  // namespace goldfish::fsimage
