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
#include "android/base/win32_security.h"

#include <sddl.h>
#include <windows.h>

#include "gtest/gtest.h"

namespace android {
namespace base {

TEST(Win32Security, GetCurrentUserSid) {
    auto res = Win32Security::GetCurrentUserSid();
    ASSERT_TRUE(res.ok()) << res.status().message();
    EXPECT_FALSE(res->empty());
    EXPECT_TRUE(IsValidSid(res->data()));
}

TEST(Win32Security, GetLocalSystemSid) {
    auto res = Win32Security::GetLocalSystemSid();
    ASSERT_TRUE(res.ok()) << res.status().message();
    EXPECT_FALSE(res->empty());
    EXPECT_TRUE(IsValidSid(res->data()));

    // Verify it is actually the System SID (S-1-5-18)
    LPWSTR szSid = nullptr;
    ASSERT_TRUE(ConvertSidToStringSidW(res->data(), &szSid));
    EXPECT_STREQ(L"S-1-5-18", szSid);
    LocalFree(szSid);
}

namespace {

void ExpectProtectedPrivateDacl(PSECURITY_DESCRIPTOR sd, BYTE expected_inheritance) {
    BOOL daclPresent = FALSE;
    BOOL daclDefaulted = FALSE;
    PACL pDacl = nullptr;
    ASSERT_TRUE(GetSecurityDescriptorDacl(sd, &daclPresent, &pDacl, &daclDefaulted));
    EXPECT_TRUE(daclPresent);
    EXPECT_NE(nullptr, pDacl);

    SECURITY_DESCRIPTOR_CONTROL control = 0;
    DWORD revision = 0;
    ASSERT_TRUE(GetSecurityDescriptorControl(sd, &control, &revision));
    EXPECT_TRUE(control & SE_DACL_PROTECTED);

    ACL_SIZE_INFORMATION aclInfo{};
    ASSERT_TRUE(GetAclInformation(pDacl, &aclInfo, sizeof(aclInfo), AclSizeInformation));
    EXPECT_EQ(aclInfo.AceCount, static_cast<DWORD>(2));
    for (DWORD i = 0; i < aclInfo.AceCount; ++i) {
        LPVOID aceRaw = nullptr;
        ASSERT_TRUE(GetAce(pDacl, i, &aceRaw));
        const auto* header = static_cast<const ACE_HEADER*>(aceRaw);
        EXPECT_EQ(
                static_cast<BYTE>(header->AceFlags & (OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE)),
                expected_inheritance);
    }
}

}  // namespace

TEST(Win32Security, SetPrivateDacl) {
    SECURITY_DESCRIPTOR sd;
    auto res = Win32Security::SetPrivateDacl(&sd);
    ASSERT_TRUE(res.ok()) << res.status().message();
    ExpectProtectedPrivateDacl(&sd, 0);
}

TEST(Win32Security, SetPrivateDirectoryDacl) {
    SECURITY_DESCRIPTOR sd;
    auto res = Win32Security::SetPrivateDirectoryDacl(&sd);
    ASSERT_TRUE(res.ok()) << res.status().message();
    ExpectProtectedPrivateDacl(&sd, OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE);
}

}  // namespace base
}  // namespace android
