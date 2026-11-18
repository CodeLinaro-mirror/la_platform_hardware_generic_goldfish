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

#include <fcntl.h>
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#ifndef _WIN32
#include <sys/resource.h>
#include <unistd.h>
#else
#include <io.h>
#include <windows.h>
#endif

#include "absl/status/status_matchers.h"

namespace android::base {

using ::absl_testing::IsOk;

TEST(FdUtil, set_all_fds_cloexec) {
#ifndef _WIN32
    int fds[2];
    ASSERT_EQ(0, pipe(fds));

    // Explicitly clear CLOEXEC to ensure we are testing our utility.
    fcntl(fds[0], F_SETFD, 0);
    fcntl(fds[1], F_SETFD, 0);

    ASSERT_FALSE(fcntl(fds[0], F_GETFD) & FD_CLOEXEC);
    ASSERT_FALSE(fcntl(fds[1], F_GETFD) & FD_CLOEXEC);

    SetAllFdsCloexec();

    EXPECT_TRUE(fcntl(fds[0], F_GETFD) & FD_CLOEXEC);
    EXPECT_TRUE(fcntl(fds[1], F_GETFD) & FD_CLOEXEC);

    close(fds[0]);
    close(fds[1]);
#else
    int fd = _open("NUL", 0);  // _O_RDONLY is 0
    ASSERT_NE(-1, fd);

    HANDLE h = reinterpret_cast<HANDLE>(_get_osfhandle(fd));
    // Ensure it is inheritable first.
    SetHandleInformation(h, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);

    DWORD flags;
    ASSERT_TRUE(GetHandleInformation(h, &flags));
    ASSERT_TRUE(flags & HANDLE_FLAG_INHERIT);

    // Disable test handler as the function can trigger SEH.
    _invalid_parameter_handler oldHandler = _set_thread_local_invalid_parameter_handler(
            [](const wchar_t*, const wchar_t*, const wchar_t*, unsigned int, uintptr_t) {});
    SetAllFdsCloexec();
    _set_thread_local_invalid_parameter_handler(oldHandler);

    ASSERT_TRUE(GetHandleInformation(h, &flags));
    EXPECT_FALSE(flags & HANDLE_FLAG_INHERIT);

    _close(fd);
#endif
}

TEST(FdUtil, raise_file_descriptor_limit_noop_when_already_satisfied) {
    EXPECT_THAT(RaiseFileDescriptorLimit(1), IsOk());
}

#ifndef _WIN32
TEST(FdUtil, raise_file_descriptor_limit_raises_lowered_soft_limit) {
    struct rlimit original{};
    ASSERT_EQ(0, ::getrlimit(RLIMIT_NOFILE, &original));
    if (original.rlim_cur == RLIM_INFINITY || original.rlim_cur <= 64) {
        GTEST_SKIP() << "Soft RLIMIT_NOFILE is not suitable for lowering/raising in test.";
    }

    struct rlimit lowered = original;
    lowered.rlim_cur = original.rlim_cur - 1;
    ASSERT_EQ(0, ::setrlimit(RLIMIT_NOFILE, &lowered));

    EXPECT_THAT(RaiseFileDescriptorLimit(original.rlim_cur), IsOk());

    struct rlimit restored{};
    ASSERT_EQ(0, ::getrlimit(RLIMIT_NOFILE, &restored));
    EXPECT_EQ(original.rlim_cur, restored.rlim_cur);

    // Ensure original limits are restored even if expectations above fail.
    (void)::setrlimit(RLIMIT_NOFILE, &original);
}

TEST(FdUtil, raise_file_descriptor_limit_clamps_to_hard_limit) {
    struct rlimit original{};
    ASSERT_EQ(0, ::getrlimit(RLIMIT_NOFILE, &original));
    if (original.rlim_max == RLIM_INFINITY || original.rlim_max <= 64) {
        GTEST_SKIP() << "Hard RLIMIT_NOFILE is not suitable for clamping test.";
    }

    if (original.rlim_cur >= original.rlim_max) {
        struct rlimit lowered = original;
        lowered.rlim_cur = original.rlim_max - 1;
        ASSERT_EQ(0, ::setrlimit(RLIMIT_NOFILE, &lowered));
    }

    EXPECT_THAT(RaiseFileDescriptorLimit(static_cast<uint64_t>(original.rlim_max) + 1024), IsOk());

    struct rlimit updated{};
    ASSERT_EQ(0, ::getrlimit(RLIMIT_NOFILE, &updated));
    EXPECT_EQ(original.rlim_max, updated.rlim_cur);

    (void)::setrlimit(RLIMIT_NOFILE, &original);
}
#endif

}  // namespace android::base
