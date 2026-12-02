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

#include "data_contexts.h"

#include <string>

#include "absl/strings/str_cat.h"
#include "gtest/gtest.h"

#include "network_state.h"

namespace goldfish::legacy {
namespace {

TEST(DataContextsTest, ManagesMultipleContextsAndIpTypes) {
    DataContexts data(/*legacy_wifi=*/false);

    EXPECT_EQ(data.HandleDefineContext("=?"), "+CGDCONT: (1-1),\"IP\",,,(0-2),(0-4)\rOK");
    EXPECT_EQ(data.HandleDefineContext("?"), "OK");
    EXPECT_EQ(data.HandleActivateContext("?"), "OK");

    EXPECT_EQ(data.HandleDefineContext("=1,\"IP\",\"internet\",,0,0"), "OK");
    EXPECT_EQ(data.HandleActivateContext("=1,0"), "OK");
    EXPECT_EQ(data.HandleActivateContext("?"), "+CGACT: 1,1\rOK");
    EXPECT_EQ(data.HandleDefineContext("?"),
              "+CGDCONT: 1,\"IP\",\"internet\",\"10.0.2.15/24\",0,0\rOK");

    // Dual-stack and IPv6 types are accepted, and PPP emits an empty address.
    EXPECT_EQ(data.HandleDefineContext("=2,\"IPV4V6\",\"ims\",,0,0"), "OK");
    EXPECT_EQ(data.HandleDefineContext("=3,\"IPV6\",\"mms\",,0,0"), "OK");
    EXPECT_EQ(data.HandleDefineContext("=4,\"PPP\",\"ppp-apn\",,0,0"), "OK");
    EXPECT_EQ(data.HandleDefineContext("?"),
              "+CGDCONT: 1,\"IP\",\"internet\",\"10.0.2.15/24\",0,0\r"
              "+CGDCONT: 2,\"IPV4V6\",\"ims\",\"10.0.2.15/24\",0,0\r"
              "+CGDCONT: 3,\"IPV6\",\"mms\",\"10.0.2.15/24\",0,0\r"
              "+CGDCONT: 4,\"PPP\",\"ppp-apn\",\"\",0,0\rOK");
    EXPECT_EQ(data.HandleActivateContext("?"),
              "+CGACT: 1,1\r+CGACT: 2,1\r+CGACT: 3,1\r+CGACT: 4,1\rOK");

    // Deactivate one context via +CGACT=0,2 and undefine via +CGDCONT=3.
    EXPECT_EQ(data.HandleActivateContext("=0,2"), "OK");
    EXPECT_EQ(data.HandleDefineContext("=3"), "OK");
    EXPECT_EQ(data.HandleActivateContext("?"), "+CGACT: 1,1\r+CGACT: 4,1\rOK");

    // Legacy AT+CGACT=1,0 no-op must preserve previously deactivated context 2.
    EXPECT_EQ(data.HandleActivateContext("=1,0"), "OK");
    EXPECT_EQ(data.HandleActivateContext("?"), "+CGACT: 1,1\r+CGACT: 4,1\rOK");

    // Single-CID reactivation works for defined CID 2 and leaves undefined CID 3 inactive.
    EXPECT_EQ(data.HandleActivateContext("=1,2"), "OK");
    EXPECT_EQ(data.HandleActivateContext("=1,3"), "OK");
    EXPECT_EQ(data.HandleActivateContext("?"), "+CGACT: 1,1\r+CGACT: 2,1\r+CGACT: 4,1\rOK");
}

TEST(DataContextsTest, AcceptsEmptyAndQuotedApns) {
    DataContexts data(/*legacy_wifi=*/false);

    EXPECT_EQ(data.HandleDefineContext("=1,\"IP\",\"\",,0,0"), "OK");
    EXPECT_EQ(data.HandleDefineContext("?"), "+CGDCONT: 1,\"IP\",\"\",\"10.0.2.15/24\",0,0\rOK");
    EXPECT_EQ(data.HandleDefineContext("=2,\"IP\",,0,0"), "OK");
    EXPECT_EQ(data.HandleDefineContext("?"),
              "+CGDCONT: 1,\"IP\",\"\",\"10.0.2.15/24\",0,0\r"
              "+CGDCONT: 2,\"IP\",\"\",\"10.0.2.15/24\",0,0\rOK");

    // An APN can be 100 bytes long (3GPP TS 23.003) and is echoed whole.
    const std::string longest_apn(100U, 'a');
    EXPECT_EQ(data.HandleDefineContext(absl::StrCat("=3,\"IP\",\"", longest_apn, "\",,0,0")), "OK");
    EXPECT_EQ(data.HandleDefineContext("?"),
              absl::StrCat("+CGDCONT: 1,\"IP\",\"\",\"10.0.2.15/24\",0,0\r"
                           "+CGDCONT: 2,\"IP\",\"\",\"10.0.2.15/24\",0,0\r"
                           "+CGDCONT: 3,\"IP\",\"",
                           longest_apn, "\",\"10.0.2.15/24\",0,0\rOK"));
}

TEST(DataContextsTest, UsesLegacyWifiAddressWhenEnabled) {
    DataContexts data(/*legacy_wifi=*/true);

    EXPECT_EQ(data.HandleDefineContext("=1,\"IP\",\"internet\",,0,0"), "OK");
    EXPECT_EQ(data.HandleDefineContext("?"),
              "+CGDCONT: 1,\"IP\",\"internet\",\"192.168.200.2/24\",0,0\rOK");
}

TEST(DataContextsTest, FormatsPhysicalChannelConfigsAndHandlesDataDial) {
    DataContexts data(/*legacy_wifi=*/false);

    EXPECT_EQ(data.FormatPhysicalChannelConfigs(DataNetworkType::kLte), "");

    EXPECT_EQ(data.HandleDefineContext("=1,\"IP\",\"internet\",,0,0"), "OK");
    EXPECT_EQ(data.FormatPhysicalChannelConfigs(DataNetworkType::kLte),
              "%CGFPCCFG: 1,5000,14,0,1\r%CGFPCCFG: 2,5000,14,0,1\r");
    EXPECT_EQ(data.FormatPhysicalChannelConfigs(DataNetworkType::kNr),
              "%CGFPCCFG: 1,50000,20,4,1\r%CGFPCCFG: 2,50000,20,4,1\r");

    bool activated = false;
    EXPECT_EQ(data.HandleDataDial("*99***1#", &activated), "OK");
    EXPECT_TRUE(activated);
    // A context that is not active can be dialed, as in QEMU-now, but brings no call up.
    activated = true;
    EXPECT_EQ(data.HandleDataDial("*99***4#", &activated), "OK");
    EXPECT_FALSE(activated);
    // *99# names no context: any active one counts.
    EXPECT_EQ(data.HandleDataDial("*99#", &activated), "OK");
    EXPECT_TRUE(activated);
    EXPECT_EQ(data.HandleDataDial("*99#", nullptr), "OK");
    EXPECT_EQ(data.HandleDataDial("*99***#", nullptr), "ERROR: BAD COMMAND");
    EXPECT_EQ(data.HandleDataDial("*99***0#", nullptr), "ERROR: BAD COMMAND");
    EXPECT_EQ(data.HandleDataDial("*99***5#", nullptr), "ERROR: BAD COMMAND");
    EXPECT_EQ(data.HandleDataDial("*99***9#", nullptr), "ERROR: BAD COMMAND");

    // Deactivating all contexts with +CGACT=0 and reactivating with +CGACT=1.
    EXPECT_EQ(data.HandleActivateContext("=0"), "OK");
    EXPECT_EQ(data.HandleActivateContext("?"), "OK");
    EXPECT_EQ(data.HandleDataDial("*99#", &activated), "OK");
    EXPECT_FALSE(activated);
    EXPECT_EQ(data.HandleActivateContext("=1"), "OK");
    EXPECT_EQ(data.HandleActivateContext("?"), "+CGACT: 1,1\rOK");
}

TEST(DataContextsTest, RejectsMalformedDataCommands) {
    DataContexts data(/*legacy_wifi=*/false);

    EXPECT_EQ(data.HandleDefineContext("=0,\"IP\",\"internet\""), "ERROR: BAD COMMAND");
    EXPECT_EQ(data.HandleDefineContext("=5,\"IP\",\"internet\""), "ERROR: BAD COMMAND");
    EXPECT_EQ(data.HandleDefineContext("=abc,\"IP\",\"internet\""), "ERROR: BAD COMMAND");
    EXPECT_EQ(data.HandleDefineContext("=1,\"IP\""), "ERROR: BAD COMMAND");
    EXPECT_EQ(data.HandleDefineContext("=1,\"UNKNOWN\",\"internet\""), "ERROR: BAD COMMAND");
    EXPECT_EQ(data.HandleDefineContext("=1,\"IP\",\"unterminated"), "ERROR: BAD COMMAND");
    EXPECT_EQ(data.HandleDefineContext("=1,\"IP\",\"bad\"apn\""), "ERROR: BAD COMMAND");
    EXPECT_EQ(data.HandleDefineContext("=1,\"IP\",\"bad\rapn\""), "ERROR: BAD COMMAND");
    EXPECT_EQ(data.HandleDefineContext("=1,\"IP\",\"bad\napn\""), "ERROR: BAD COMMAND");
    EXPECT_EQ(data.HandleDefineContext(
                      absl::StrCat("=1,\"IP\",\"", std::string(101U, 'a'), "\",,0,0")),
              "ERROR: BAD COMMAND");
    EXPECT_EQ(data.HandleDefineContext("?"), "OK");

    EXPECT_EQ(data.HandleDefineContext("=1,\"IP\",\"internet\",,0,0"), "OK");
    EXPECT_EQ(data.HandleActivateContext("=0,0"), "ERROR: BAD COMMAND");
    EXPECT_EQ(data.HandleActivateContext("=2,1"), "ERROR: BAD COMMAND");
    EXPECT_EQ(data.HandleActivateContext("=1,5"), "ERROR: BAD COMMAND");
    EXPECT_EQ(data.HandleActivateContext("=1,abc"), "ERROR: BAD COMMAND");
    EXPECT_EQ(data.HandleActivateContext("?"), "+CGACT: 1,1\rOK");
}

}  // namespace
}  // namespace goldfish::legacy
