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

#include "goldfish/fsimage/shallow_copy.h"

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "absl/status/status.h"
#include "absl/strings/match.h"
#include "absl/strings/str_format.h"

#include "android/status/status_macros.h"
#include "goldfish/file/file.h"
#include "goldfish/fsimage/qcow2.h"

namespace goldfish::fsimage {
namespace {

namespace fs = std::filesystem;

std::string_view FileTypeName(const fs::file_type type) {
    switch (type) {
    case fs::file_type::symlink:
        return "symlink";
    case fs::file_type::block:
        return "block special";
    case fs::file_type::character:
        return "character special";
    case fs::file_type::fifo:
        return "fifo";
    case fs::file_type::socket:
        return "socket";
    default:
        return "non-regular";
    }
}

absl::Status ShallowCopyDirectoryImpl(const fs::path& abs_src_dir, const fs::path& dst_dir,
                                      ShallowCopyFilter should_copy) {
    ASSIGN_OR_RETURN(const std::vector<android::base::file::DirEntry> entries,
                     android::base::file::scan_dir_entries(abs_src_dir));
    for (const auto& [src_path, type] : entries) {
        if (!should_copy(src_path, type)) {
            continue;
        }

        const fs::path dst_path = dst_dir / src_path.filename();
        if (type == fs::file_type::directory) {
            if (!android::base::file::is_dir(dst_path)) {
                RETURN_IF_ERROR(android::base::file::mkdir(dst_path, 0755));
            }
            RETURN_IF_ERROR(ShallowCopyDirectoryImpl(src_path, dst_path, should_copy));
        } else if (type == fs::file_type::regular) {
            const std::string ext = src_path.extension().string();
            if (absl::EqualsIgnoreCase(ext, ".img")) {
                continue;
            } else if (absl::EqualsIgnoreCase(ext, ".qcow2")) {
                if (!IsValidQcow2Image(src_path, /*allow_empty_backing_path=*/true)) {
                    return absl::InvalidArgumentError(
                            absl::StrFormat("Invalid qcow2 image '%s'", src_path.string()));
                }
                RETURN_IF_ERROR(CreateQcow2Overlay(dst_path, src_path));
            } else {
                RETURN_IF_ERROR(
                        android::base::file::cp_file(src_path, dst_path, /*overwrite=*/true));
            }
        } else {
            return absl::InvalidArgumentError(absl::StrFormat(
                    "Unsupported %s entry at '%s': ShallowCopyDirectory only supports regular "
                    "files and directories",
                    FileTypeName(type), src_path.string()));
        }
    }
    return absl::OkStatus();
}

}  // namespace

absl::Status ShallowCopyDirectory(const fs::path& src_dir, const fs::path& dst_dir,
                                  ShallowCopyFilter should_copy) {
    ASSIGN_OR_RETURN(const fs::path abs_src_dir, android::base::file::make_absolute(src_dir));
    return ShallowCopyDirectoryImpl(abs_src_dir.lexically_normal(), dst_dir, should_copy);
}

}  // namespace goldfish::fsimage
