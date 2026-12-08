// Copyright (C) 2015 The Android Open Source Project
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

#ifdef _WIN32
#if defined(UNICODE) || defined(_UNICODE)
#error We rely on UTF-8 codepage in the manifest
#endif
#include <windows.h>
#undef ERROR
#else
#include <unistd.h>
#endif

#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <string_view>
#include <utility>

#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/strings/str_cat.h"

#include "android/base/system.h"
#include "goldfish/file/file.h"
#include "goldfish/file/private_dir.h"
#include "goldfish/file/scoped_temp_dir.h"

namespace fs = std::filesystem;
namespace android::base {

// A class used to model a temporary directory used during testing.
// Backed by android::base::file::ScopedTempDir (honoring real host TEST_TMPDIR
// on all platforms and under root containers, with owner-only permissions).
class TestTempDir {
  public:
    // Create new instance. This also tries to create a new temporary
    // directory. |debug_name| is an optional name prefix and can be empty.
    explicit TestTempDir(std::string_view debug_name) {
        fs::path host_root = ResolveHostTempRoot();
        if (auto abs = base::file::make_absolute(host_root); abs.ok()) {
            host_root = *std::move(abs);
        } else {
            LOG(FATAL) << "Failed to make absolute Path for " << host_root
                       << " due to: " << abs.status();
        }
        host_root.make_preferred();
        if (const absl::Status s = base::file::EnsurePrivateDir(host_root); !s.ok()) {
            LOG(FATAL) << "Failed to prepare TestTempDir root " << host_root << " due to: " << s;
        }

        auto dir = base::file::ScopedTempDir::Create(host_root, SanitizePrefix(debug_name));
        if (!dir.ok()) {
            LOG(FATAL) << "Failed to create TestTempDir under " << host_root
                       << " due to: " << dir.status();
        }
        scoped_dir_ = *std::move(dir);
        path = scoped_dir_.Path();
    }

    fs::path Path() const { return path; }

    std::string PathString() const { return path.string(); }

    ~TestTempDir() = default;

    TestTempDir(const TestTempDir&) = delete;
    TestTempDir(TestTempDir&&) = delete;
    TestTempDir& operator=(const TestTempDir&) = delete;
    TestTempDir& operator=(TestTempDir&&) = delete;

    // Create the Path of a directory entry under the temporary directory.
    fs::path MakeSubPath(const fs::path& subpath) const { return path / subpath.relative_path(); }

    // Create an empty directory under the temporary directory.
    bool MakeSubDir(const fs::path& subdir) const {
        const fs::path sub_path = MakeSubPath(subdir);
        if (auto s = base::file::mkdir_recursive(sub_path, 0755); !s.ok()) {
            LOG(ERROR) << "Can't create " << sub_path << " - " << s;
            return false;
        }
        if (!base::file::exists(sub_path)) {
            LOG(WARNING) << "Created Path (" << sub_path << ") does not exist";
        }
        VLOG(1) << "Created " << sub_path;
        return true;
    }

    // Create an empty file under the temporary directory.
    bool MakeSubFile(std::string_view file) const {
        const fs::path file_path = MakeSubPath(file);
        const std::ofstream f(file_path);
        return true;
    }

  private:
    static std::string SanitizePrefix(std::string_view debug_name) {
        if (debug_name.empty() || debug_name == "." || debug_name == "..") {
            return "test";
        }
        std::string sanitized(debug_name);
        for (char& ch : sanitized) {
            if (ch == '/' || ch == '\\' || ch == '\0') {
                ch = '_';
            }
        }
        return sanitized;
    }

    static fs::path ResolveHostTempRoot() {
        // Query the real host process environment so TestTempDir remains
        // unaffected when a test installs a TestSystem with custom/invalid env.
        // Bazel creates $TEST_TMPDIR with mode 0777 (non-sticky), so nest under
        // a dedicated child directory created with 0700 / owner-only DACL.
        if (std::string test_tmpdir = System::GetEnvironmentVariable("TEST_TMPDIR");
            !test_tmpdir.empty()) {
            return fs::path(std::move(test_tmpdir)) / "test_temp_dir";
        }
#ifdef _WIN32
        DWORD len = ::GetTempPathA(0, nullptr);
        if (len > 0) {
            std::string result(static_cast<size_t>(len), '\0');
            const DWORD written = ::GetTempPathA(len, result.data());
            if (written > 0 && written <= len) {
                result.resize(static_cast<size_t>(written));
                return fs::path(std::move(result)) / "AndroidEmulatorTest";
            }
        }
        return fs::path("C:\\Temp\\AndroidEmulatorTest");
#else
        fs::path base = "/tmp";
        if (std::string tmpdir = System::GetEnvironmentVariable("TMPDIR"); !tmpdir.empty()) {
            base = fs::path(std::move(tmpdir));
        }
        return base / absl::StrCat("android-test-", static_cast<unsigned int>(::geteuid()));
#endif
    }

    base::file::ScopedTempDir scoped_dir_;

  public:
    static std::string GenerateRandomString(int length = 8) {
        const std::string allowed_chars =
                "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
        std::random_device rd;
        std::mt19937 gen(rd());
        std::uniform_int_distribution<> distrib(0, static_cast<int>(allowed_chars.size()) - 1);

        std::string random_str;
        random_str.reserve(length);
        for (int i = 0; i < length; ++i) {
            random_str += allowed_chars[distrib(gen)];
        }
        return random_str;
    }

    fs::path path;
};

}  // namespace android::base
