// Copyright 2014 The Android Open Source Project
//
// This software is licensed under the terms of the GNU General Public
// License version 2, as published by the Free Software Foundation, and
// may be copied, distributed, and modified under those terms.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.

#include "grpc_device.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/strings/str_replace.h"
#include "gmock/gmock.h"

#include "android/base/testing/test_temp_dir.h"
#include "android/cmdline_definitions.h"
#include "android/status/status_matcher_macros.h"
#include "fake_emulator.h"

namespace android::goldfish::test {

TEST(Grpc, DefaultPort) {
    EmulatorPorts ports{.serial_number = 5560};
    FakeEmulator emu(std::move(ports), {});

    GrpcDevice dev(/*netsim_cellular=*/false);
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_THAT(dev.getQemuParameters(emu.config()),
                testing::ElementsAre(
                        testing::Eq("-device"),
                        testing::StartsWith("grpc,port=8560,token=false,jwt=false,allowlist=")));
}

TEST(Grpc, CustomPort) {
    AndroidOptions opts{.grpc = "1000"};
    FakeEmulator emu(std::move(opts));

    GrpcDevice dev(/*netsim_cellular=*/false);
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_THAT(dev.getQemuParameters(emu.config()),
                testing::ElementsAre(
                        testing::Eq("-device"),
                        testing::StartsWith("grpc,port=1000,token=false,jwt=false,allowlist=")));
}

TEST(Grpc, CustomPortWithToken) {
    AndroidOptions opts{.grpc = "1000", .grpc_use_token = true};
    FakeEmulator emu(std::move(opts));

    GrpcDevice dev(/*netsim_cellular=*/false);
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_THAT(dev.getQemuParameters(emu.config()),
                testing::ElementsAre(
                        testing::Eq("-device"),
                        testing::StartsWith("grpc,port=1000,token=true,jwt=false,allowlist=")));
}

TEST(Grpc, CustomPortWithJwt) {
    AndroidOptions opts{.grpc = "1000", .grpc_use_jwt = true};
    FakeEmulator emu(std::move(opts));

    GrpcDevice dev(/*netsim_cellular=*/false);
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_THAT(dev.getQemuParameters(emu.config()),
                testing::ElementsAre(
                        testing::Eq("-device"),
                        testing::StartsWith("grpc,port=1000,token=false,jwt=true,allowlist=")));
}

TEST(Grpc, DefaultAllowlist) {
    EmulatorPorts ports{.serial_number = 5560};
    FakeEmulator emu(std::move(ports), {});

    GrpcDevice dev(/*netsim_cellular=*/false);
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_THAT(dev.getQemuParameters(emu.config()),
                testing::ElementsAre(
                        testing::Eq("-device"),
                        testing::MatchesRegex(absl::StrCat(
                                ".*allowlist=.*goldfish\\+",
                                absl::StrReplaceAll(
                                        std::filesystem::path(
                                                "/emulator/launcher/lib/emulator_access.json")
                                                .make_preferred()
                                                .string(),
                                        {{"\\", "\\\\"}}),
                                ".*"))));
}

TEST(Grpc, CustomAllowlist) {
    android::base::TestTempDir tmp_dir("Grpc_CustomAllowList");
    std::string allowlist_path = tmp_dir.Path().append("allowlist.json").string();
    EXPECT_TRUE(tmp_dir.MakeSubFile("allowlist.json"));
    // AndroidOptions requires a non-const char*.
    std::vector<char> allowlist_vec(allowlist_path.begin(), allowlist_path.end());
    allowlist_vec.push_back('\0');

    AndroidOptions opts{.grpc_allowlist = allowlist_vec.data()};
    FakeEmulator emu(std::move(opts));

    GrpcDevice dev(/*netsim_cellular=*/false);
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_THAT(
            dev.getQemuParameters(emu.config()),
            testing::ElementsAre(testing::Eq("-device"),
                                 testing::HasSubstr(std::string("allowlist=") + allowlist_path)));
}

TEST(Grpc, EscapesCommasInPaths) {
    android::base::TestTempDir tmp_dir("Grpc_EscapesCommasInPaths");
    EXPECT_TRUE(tmp_dir.MakeSubDir("dir,with,comma"));
    EXPECT_TRUE(tmp_dir.MakeSubFile("dir,with,comma/allow,list.json"));
    std::string allowlist_path = (tmp_dir.Path() / "dir,with,comma" / "allow,list.json").string();
    std::vector<char> allowlist_vec(allowlist_path.begin(), allowlist_path.end());
    allowlist_vec.push_back('\0');

    AndroidOptions opts{.grpc_allowlist = allowlist_vec.data()};
    FakeEmulator emu(std::move(opts));
    emu.user_paths().discovery_directory = "/home/Doe, Jane/.android/avd/running";
    emu.emulator_paths().launcher_directory = "/opt/Android, SDK/emulator";

    GrpcDevice dev(/*netsim_cellular=*/false);
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_THAT(
            dev.getQemuParameters(emu.config()),
            testing::ElementsAre(
                    testing::Eq("-device"),
                    testing::AllOf(
                            testing::HasSubstr("allowlist=" +
                                               Device::EscapeQemuOptionValue(allowlist_path)),
                            testing::HasSubstr(
                                    "discovery_dir=" +
                                    Device::EscapeQemuOptionValue(
                                            emu.user_paths().discovery_directory.string())),
                            testing::HasSubstr(
                                    "launcher_dir=" +
                                    Device::EscapeQemuOptionValue(
                                            emu.emulator_paths().launcher_directory.string())))));
}

TEST(Grpc, EnablesNetsimModemWhenRequested) {
    EmulatorPorts ports{.serial_number = 5560};
    FakeEmulator emu(std::move(ports), {});

    GrpcDevice dev(/*netsim_cellular=*/true);
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_THAT(
            dev.getQemuParameters(emu.config()),
            testing::ElementsAre(testing::Eq("-device"), testing::HasSubstr("netsim_modem=true")));
}

TEST(Grpc, OmitsCmdlineTagsByDefaultAndPreservesQtHideWindowEmbeddedFlag) {
    FakeEmulator default_emu(AndroidOptions{});
    GrpcDevice default_dev(/*netsim_cellular=*/false);
    EXPECT_OK(default_dev.initialize(default_emu.config()));
    EXPECT_THAT(default_dev.getQemuParameters(default_emu.config()),
                testing::ElementsAre(
                        testing::Eq("-device"),
                        testing::AllOf(testing::HasSubstr("embedded=false"),
                                       testing::Not(testing::HasSubstr("cmdline_tags=")))));

    AndroidOptions embedded_opts{.qt_hide_window = 1};
    FakeEmulator embedded_emu(std::move(embedded_opts));
    GrpcDevice embedded_dev(/*netsim_cellular=*/false);
    EXPECT_OK(embedded_dev.initialize(embedded_emu.config()));
    EXPECT_THAT(embedded_dev.getQemuParameters(embedded_emu.config()),
                testing::ElementsAre(
                        testing::Eq("-device"),
                        testing::AllOf(testing::HasSubstr("embedded=true"),
                                       testing::Not(testing::HasSubstr("cmdline_tags=")))));
}

TEST(Grpc, ForwardsRepeatableCmdlineTagsEncodedWithoutEnablingEmbedded) {
    char tag_studio[] = "Studio";
    ParamList single_tag{.param = tag_studio, .next = nullptr};
    AndroidOptions opts{.tag = &single_tag};
    FakeEmulator emu(std::move(opts));

    GrpcDevice dev(/*netsim_cellular=*/false);
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_THAT(dev.getQemuParameters(emu.config()),
                testing::ElementsAre(testing::Eq("-device"),
                                     testing::AllOf(testing::HasSubstr("embedded=false"),
                                                    testing::EndsWith(",cmdline_tags=|U3R1ZGlv"))));

    char tag_experimental[] = "experimental";
    ParamList second_tag{.param = tag_experimental, .next = nullptr};
    ParamList first_tag{.param = tag_studio, .next = &second_tag};
    AndroidOptions multi_opts{.qt_hide_window = 1, .tag = &first_tag};
    FakeEmulator multi_emu(std::move(multi_opts));
    GrpcDevice multi_dev(/*netsim_cellular=*/false);
    EXPECT_OK(multi_dev.initialize(multi_emu.config()));
    EXPECT_THAT(
            multi_dev.getQemuParameters(multi_emu.config()),
            testing::ElementsAre(
                    testing::Eq("-device"),
                    testing::AllOf(testing::HasSubstr("embedded=true"),
                                   testing::EndsWith(",cmdline_tags=|U3R1ZGlv|ZXhwZXJpbWVudGFs"))));

    char tag_with_commas[] = "Studio,Canary,2026";
    char tag_with_delimiters[] = "a|b%c d";
    ParamList special_second{.param = tag_with_delimiters, .next = nullptr};
    ParamList special_first{.param = tag_with_commas, .next = &special_second};
    AndroidOptions special_opts{.tag = &special_first};
    FakeEmulator special_emu(std::move(special_opts));
    GrpcDevice special_dev(/*netsim_cellular=*/false);
    EXPECT_OK(special_dev.initialize(special_emu.config()));
    EXPECT_THAT(special_dev.getQemuParameters(special_emu.config()),
                testing::ElementsAre(
                        testing::Eq("-device"),
                        testing::EndsWith(",cmdline_tags=|U3R1ZGlvLENhbmFyeSwyMDI2|YXxiJWMgZA")));

    char empty_tag[] = "";
    ParamList empty_second{.param = empty_tag, .next = nullptr};
    ParamList empty_first{.param = empty_tag, .next = &empty_second};
    AndroidOptions single_empty_opts{.tag = &empty_second};
    FakeEmulator single_empty_emu(std::move(single_empty_opts));
    GrpcDevice single_empty_dev(/*netsim_cellular=*/false);
    EXPECT_OK(single_empty_dev.initialize(single_empty_emu.config()));
    EXPECT_THAT(single_empty_dev.getQemuParameters(single_empty_emu.config()),
                testing::ElementsAre(testing::Eq("-device"), testing::EndsWith(",cmdline_tags=|")));

    AndroidOptions double_empty_opts{.tag = &empty_first};
    FakeEmulator double_empty_emu(std::move(double_empty_opts));
    GrpcDevice double_empty_dev(/*netsim_cellular=*/false);
    EXPECT_OK(double_empty_dev.initialize(double_empty_emu.config()));
    EXPECT_THAT(
            double_empty_dev.getQemuParameters(double_empty_emu.config()),
            testing::ElementsAre(testing::Eq("-device"), testing::EndsWith(",cmdline_tags=||")));
}

}  // namespace android::goldfish::test
