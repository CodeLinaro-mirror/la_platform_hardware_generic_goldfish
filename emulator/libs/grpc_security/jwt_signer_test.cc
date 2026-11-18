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
#include "android/emulation/control/jwt_signer.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/strings/str_cat.h"
#include "absl/time/clock.h"
#include "absl/time/simulated_clock.h"
#include "absl/time/time.h"

#include "android/base/testing/test_file_util.h"
#include "android/base/testing/test_temp_dir.h"
#include "android/emulation/control/allow_list.h"
#include "android/emulation/control/basic_token_auth.h"
#include "android/emulation/control/jwt_token_auth.h"
#include "goldfish/file/file_atomic.h"

namespace android::emulation::control {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::StatusIs;
using ::android::base::TestTempDir;
using ::testing::AllOf;
using ::testing::HasSubstr;

TEST(JwtSignerTest, RejectsEmptyIssuerAndNonPositiveTtl) {
    EXPECT_THAT(JwtSigner::Create(/*issuer=*/""),
                StatusIs(absl::StatusCode::kInvalidArgument,
                         AllOf(HasSubstr("issuer claim is empty"), HasSubstr("android-console"))));

    EXPECT_THAT(JwtSigner::Create("android-console", JwtSigner::DefaultConsoleRoles(),
                                  absl::ZeroDuration()),
                StatusIs(absl::StatusCode::kInvalidArgument,
                         AllOf(HasSubstr("android-console"), HasSubstr("greater than 0s"))));
}

TEST(JwtSignerTest, MintsTokensAuthorizedForDefaultV1AndV2Endpoints) {
    auto signer = JwtSigner::Create();
    ASSERT_THAT(signer, IsOk());
    EXPECT_EQ((*signer)->Issuer(), "android-console");
    EXPECT_FALSE((*signer)->PublicJwkSet().empty());

    std::filesystem::path emu_access = std::filesystem::path(
            "goldfish+/emulator/libs/grpc_security/data/emulator_access.json");
    std::ifstream access_stream(android::base::internal::RunfilesPath(emu_access));
    ASSERT_TRUE(access_stream.good());
    auto allow_list = AllowList::FromStream(access_stream);

    TestTempDir jwk_dir(absl::StrCat("jwt_signer_test_", TestTempDir::GenerateRandomString()));
    std::filesystem::path key_file = jwk_dir.Path() / "custom_key_0.jwk";
    ASSERT_THAT(
            android::base::file::CreatePrivateFileExclusive(key_file, (*signer)->PublicJwkSet()),
            IsOk());

    // JwtTokenAuth's JwkDirectoryObserver::Start() synchronously scans jwk_dir
    // and loads custom_key_0.jwk during construction.
    JwtTokenAuth auth(jwk_dir.Path(), jwk_dir.Path() / "active.jwk", allow_list.get());
    auto token = (*signer)->GetBearerToken();
    ASSERT_THAT(token, IsOk());
    std::string bearer = absl::StrCat("Bearer ", *token);

    EXPECT_THAT(
            auth.IsTokenValid("/android.emulation.control.EmulatorController/setVmState", bearer),
            IsOk());
    EXPECT_THAT(
            auth.IsTokenValid("/android.emulation.control.SnapshotService/ListSnapshots", bearer),
            IsOk());
    EXPECT_THAT(auth.IsTokenValid("/android.emulation.v2.HypervisorService/StopVm", bearer),
                IsOk());
    EXPECT_THAT(auth.IsTokenValid("/android.emulation.v2.RtcService/RequestRtcStream", bearer),
                IsOk());
}

TEST(JwtSignerTest, SupportsUnicodeClaimsAndRefreshesExpiredToken) {
    absl::SimulatedClock clock(absl::Now());
    auto signer = JwtSigner::Create("console-测试_🚀_é", {"aemu.role.测试_🚀_é"},
                                    JwtSigner::kDefaultTokenTtl, clock);
    ASSERT_THAT(signer, IsOk());

    auto first_token = (*signer)->GetBearerToken();
    ASSERT_THAT(first_token, IsOk());

    // Within the 14-minute cache window (15m TTL - 1m refresh margin), the cached token is reused.
    clock.AdvanceTime(absl::Minutes(5));
    auto cached_token = (*signer)->GetBearerToken();
    ASSERT_THAT(cached_token, IsOk());
    EXPECT_EQ(*cached_token, *first_token);

    // Advancing past the refresh threshold (+15m total >= 14m) deterministically mints a new token.
    clock.AdvanceTime(absl::Minutes(10));
    auto refreshed_token = (*signer)->GetBearerToken();
    ASSERT_THAT(refreshed_token, IsOk());
    EXPECT_NE(*refreshed_token, *first_token);
}

}  // namespace
}  // namespace android::emulation::control
