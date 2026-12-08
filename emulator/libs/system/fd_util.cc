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

#include "android/base/fd_util.h"

#include <cerrno>
#include <cstdint>
#include <utility>

#ifdef _WIN32
#include <crtdbg.h>
#include <io.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/resource.h>
#include <unistd.h>
#endif

#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/strings/str_cat.h"

namespace android::base {

void SetAllFdsCloexec() {
#if !defined(NDEBUG) && defined(_WIN32)
    // The debug build CRT will fail an assertion (pops up dialog box).when invalid fd is passed.
    _CrtSetReportMode(_CRT_ASSERT, 0);
#endif
    // We could use _getmaxstdio() or getdtablesize() but for now it is sufficient to limit to 100.
    for (int fd = 3; fd < 100; ++fd) {
#if defined(_WIN32)
        HANDLE h = reinterpret_cast<HANDLE>(_get_osfhandle(fd));
        if (h != (HANDLE)-1 && h != NULL) {
            SetHandleInformation(h, HANDLE_FLAG_INHERIT, 0);
        }
#else
        int flags = ::fcntl(fd, F_GETFD);
        if (flags != -1) {
            ::fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
        }
#endif
    }
}

absl::Status RaiseFileDescriptorLimit(uint64_t min_open_files) {
#if defined(_WIN32)
    (void)min_open_files;
    return absl::OkStatus();
#else
    struct rlimit limit{};
    if (::getrlimit(RLIMIT_NOFILE, &limit) != 0) {
        const int err = errno;
        return absl::ErrnoToStatus(
                err,
                absl::StrCat("Failed to query RLIMIT_NOFILE soft file descriptor limit. If the "
                             "emulator hits file descriptor exhaustion (EMFILE), increase the "
                             "shell open file limit with 'ulimit -n ",
                             min_open_files, "'"));
    }
    const rlim_t requested = static_cast<rlim_t>(min_open_files);
    if (limit.rlim_cur == RLIM_INFINITY || limit.rlim_cur >= requested) {
        return absl::OkStatus();
    }
    const rlim_t target = (limit.rlim_max == RLIM_INFINITY || limit.rlim_max > requested)
                                  ? requested
                                  : limit.rlim_max;
    if (target <= limit.rlim_cur) {
        return absl::OkStatus();
    }
    const rlim_t previous = std::exchange(limit.rlim_cur, target);
    if (::setrlimit(RLIMIT_NOFILE, &limit) != 0) {
        const int err = errno;
        return absl::ErrnoToStatus(
                err, absl::StrCat("Failed to raise RLIMIT_NOFILE soft file descriptor limit from ",
                                  previous, " to ", target, " (hard limit ", limit.rlim_max,
                                  "). Increase the shell open file limit with 'ulimit -n ",
                                  min_open_files, "' if needed"));
    }
    VLOG(1) << "Raised RLIMIT_NOFILE soft file descriptor limit from " << previous << " to "
            << target << ".";
    return absl::OkStatus();
#endif
}

}  // namespace android::base
