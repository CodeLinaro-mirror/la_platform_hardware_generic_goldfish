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

#include "network_state.h"

#include <optional>
#include <string>

#include "gtest/gtest.h"

namespace goldfish::legacy {
namespace {

TEST(NetworkStateTest, HandlesLegacyTechnologyIndicesAndDoneReply) {
    NetworkState net;

    EXPECT_EQ(net.HandleTechnology("=?"), "+CTEC: 0,1,2,3\rOK");
    EXPECT_EQ(net.HandleTechnology("?"), "+CTEC: 0,f\rOK");

    // Setting the same tech with a new preferred mask replies DONE (keeps phone GSM).
    EXPECT_EQ(net.HandleTechnology("=0,\"201\""), "+CTEC: DONE\rOK");
    EXPECT_EQ(net.HandleTechnology("?"), "+CTEC: 0,201\rOK");

    // Switching to WCDMA (1) and CDMA (2) returns the new legacy index.
    EXPECT_EQ(net.HandleTechnology("=1,\"f\""), "+CTEC: 1\rOK");
    EXPECT_EQ(net.HandleTechnology("?"), "+CTEC: 1,f\rOK");
    EXPECT_EQ(net.HandleTechnology("=2,\"f\""), "+CTEC: 2\rOK");

    // Unknown/malformed technology values are rejected without mutating state.
    EXPECT_EQ(net.HandleTechnology("=4,\"10\""), "ERROR: BAD COMMAND");
    EXPECT_EQ(net.HandleTechnology("=abc"), "ERROR: BAD COMMAND");
    EXPECT_EQ(net.HandleTechnology("=0,\"zzzz\""), "ERROR: BAD COMMAND");
    EXPECT_EQ(net.HandleTechnology("?"), "+CTEC: 2,f\rOK");

    EXPECT_EQ(net.HandleTechnology("=0,\"1\""), "+CTEC: 0\rOK");
    EXPECT_EQ(net.HandleTechnology("?"), "+CTEC: 0,1\rOK");
}

TEST(NetworkStateTest, TechnologyRejectsZeroMaskAndReconcilesExcludedActiveTech) {
    NetworkState net;

    // Zero or empty-legacy preferred masks must be rejected without mutating preferred_mask_.
    EXPECT_EQ(net.HandleTechnology("=0,\"0\""), "ERROR: BAD COMMAND");
    EXPECT_EQ(net.HandleTechnology("=0,\"10\""), "ERROR: BAD COMMAND");
    EXPECT_EQ(net.HandleTechnology("?"), "+CTEC: 0,f\rOK");

    // RIL sends AT+CTEC=<current>,"<mask>" when switching preferred mode (e.g. CDMA-only 0x4);
    // when the mask excludes the active tech, the modem must switch and report the new tech.
    EXPECT_EQ(net.HandleTechnology("=0,\"4\""), "+CTEC: 2\rOK");
    EXPECT_EQ(net.HandleTechnology("?"), "+CTEC: 2,4\rOK");

    // Multi-byte priority mask: higher byte wins (byte 1 bit 3 = EVDO beats byte 0 bit 0 = GSM).
    EXPECT_EQ(net.HandleTechnology("=2,\"801\""), "+CTEC: 3\rOK");
    EXPECT_EQ(net.HandleTechnology("?"), "+CTEC: 3,801\rOK");
}

TEST(NetworkStateTest, FormatsVoiceAndDataRegistrationWithLegacyFormats) {
    NetworkState net;
    bool queried = false;

    // Voice registration omits 5th <AcT> field (3 commas in mode 2).
    EXPECT_EQ(net.HandleVoiceRegistration("?", &queried), "+CREG: 2,1, \"0003\", \"005b\"\rOK");
    EXPECT_TRUE(queried);
    EXPECT_EQ(net.HandleVoiceRegistration("=1", nullptr), "OK");
    EXPECT_EQ(net.HandleVoiceRegistration("?", nullptr), "+CREG: 1,1\rOK");
    EXPECT_EQ(net.HandleVoiceRegistration("=0", nullptr), "OK");
    EXPECT_EQ(net.HandleVoiceRegistration("?", nullptr), "+CREG: 0,1\rOK");
    EXPECT_EQ(net.HandleVoiceRegistration("=9", nullptr), "ERROR: BAD COMMAND");

    // Data registration emits 5th hex RIL_RadioTechnology ("000e" = LTE).
    queried = false;
    EXPECT_EQ(net.HandleDataRegistration("?", /*phys_channel_cfg_enabled=*/false, &queried),
              "+CGREG: 2,1,\"0003\",\"005b\",\"000e\"\rOK");
    EXPECT_TRUE(queried);
    EXPECT_EQ(net.HandleDataRegistration("=1", /*phys_channel_cfg_enabled=*/false, nullptr), "OK");
    EXPECT_EQ(net.HandleDataRegistration("?", /*phys_channel_cfg_enabled=*/false, nullptr),
              "+CGREG: 1,1,\"0003\",\"005b\",\"000e\"\rOK");

    // 5G NR (0x0014) downgrades to LTE (0x000e) until %CGFPCCFG=1 is enabled.
    net.SetDataNetworkType(DataNetworkType::kNr);
    EXPECT_EQ(net.HandleDataRegistration("?", /*phys_channel_cfg_enabled=*/false, nullptr),
              "+CGREG: 1,1,\"0003\",\"005b\",\"000e\"\rOK");
    EXPECT_EQ(net.HandleDataRegistration("?", /*phys_channel_cfg_enabled=*/true, nullptr),
              "+CGREG: 1,1,\"0003\",\"005b\",\"0014\"\rOK");
}

TEST(NetworkStateTest, HandlesOperatorsWhenRadioOffHomeAndRoaming) {
    NetworkState net;

    EXPECT_EQ(net.HandleOperatorSelection("?", /*radio_on=*/false), "+COPS: 0,0,0\rOK");
    EXPECT_EQ(net.HandleOperatorCompoundQuery(/*radio_on=*/false), "+CME ERROR: 30");

    EXPECT_EQ(net.HandleOperatorSelection("?", /*radio_on=*/true), "+COPS: 0,2,310260\rOK");
    EXPECT_EQ(net.HandleOperatorSelection("=?", /*radio_on=*/true),
              "+COPS: (1,\"Android\",\"Android\",\"310260\"), "
              "(1,\"TelKila\",\"TelKila\",\"310295\")\rOK");
    EXPECT_EQ(net.HandleOperatorCompoundQuery(/*radio_on=*/true),
              "+COPS: 0,0,\"Android\"\r+COPS: 0,1,\"Android\"\r+COPS: 0,2,\"310260\"\rOK");

    // Manual roaming selection switches active operator to TelKila (310295).
    EXPECT_EQ(net.HandleOperatorSelection("=1,2,\"310295\"", /*radio_on=*/true), "OK");
    EXPECT_EQ(net.HandleOperatorSelection("?", /*radio_on=*/true), "+COPS: 1,2,310295\rOK");
    EXPECT_EQ(net.HandleOperatorCompoundQuery(/*radio_on=*/true),
              "+COPS: 1,0,\"TelKila\"\r+COPS: 1,1,\"TelKila\"\r+COPS: 1,2,\"310295\"\rOK");

    // Unknown operator rejected.
    EXPECT_EQ(net.HandleOperatorSelection("=1,2,\"999999\"", /*radio_on=*/true), "+CME ERROR: 30");
    // Deregister clears active operator; automatic selection (+COPS=0) recovers to home.
    EXPECT_EQ(net.HandleOperatorSelection("=2", /*radio_on=*/true), "OK");
    EXPECT_EQ(net.HandleOperatorSelection("?", /*radio_on=*/true), "+COPS: 0,0,0\rOK");
    EXPECT_EQ(net.HandleOperatorSelection("=0", /*radio_on=*/true), "OK");
    EXPECT_EQ(net.HandleOperatorSelection("?", /*radio_on=*/true), "+COPS: 0,2,310260\rOK");
    EXPECT_EQ(net.HandleOperatorCompoundQuery(/*radio_on=*/true),
              "+COPS: 0,0,\"Android\"\r+COPS: 0,1,\"Android\"\r+COPS: 0,2,\"310260\"\rOK");

    // Format selection (+COPS=3,<fmt>) across 0/1/2 and manual selection by long/short names.
    EXPECT_EQ(net.HandleOperatorSelection("=3,0", /*radio_on=*/true), "OK");
    EXPECT_EQ(net.HandleOperatorSelection("?", /*radio_on=*/true), "+COPS: 0,0,\"Android\"\rOK");
    EXPECT_EQ(net.HandleOperatorSelection("=3,1", /*radio_on=*/true), "OK");
    EXPECT_EQ(net.HandleOperatorSelection("?", /*radio_on=*/true), "+COPS: 0,1,\"Android\"\rOK");
    EXPECT_EQ(net.HandleOperatorSelection("=3,2", /*radio_on=*/true), "OK");
    EXPECT_EQ(net.HandleOperatorSelection("?", /*radio_on=*/true), "+COPS: 0,2,310260\rOK");
    EXPECT_EQ(net.HandleOperatorSelection("=3,9", /*radio_on=*/true), "ERROR: BAD COMMAND");

    EXPECT_EQ(net.HandleOperatorSelection("=1,0,\"TelKila\"", /*radio_on=*/true), "OK");
    EXPECT_EQ(net.HandleOperatorSelection("?", /*radio_on=*/true), "+COPS: 1,0,\"TelKila\"\rOK");
    EXPECT_EQ(net.HandleOperatorSelection("=1,1,\"Android\"", /*radio_on=*/true), "OK");
    EXPECT_EQ(net.HandleOperatorSelection("?", /*radio_on=*/true), "+COPS: 1,1,\"Android\"\rOK");

    // Trailing arguments on modes 0 and 2 are rejected.
    EXPECT_EQ(net.HandleOperatorSelection("=0,garbage", /*radio_on=*/true), "ERROR: BAD COMMAND");
    EXPECT_EQ(net.HandleOperatorSelection("=2,garbage", /*radio_on=*/true), "ERROR: BAD COMMAND");
}

TEST(NetworkStateTest, CompoundOperatorQueryResetsCopsFormatToNumeric) {
    NetworkState net;

    EXPECT_EQ(net.HandleOperatorSelection("=3,0", /*radio_on=*/true), "OK");
    EXPECT_EQ(net.HandleOperatorSelection("?", /*radio_on=*/true), "+COPS: 0,0,\"Android\"\rOK");

    // Compound query ends with +COPS=3,2, so subsequent +COPS? must report numeric format (2).
    EXPECT_EQ(net.HandleOperatorCompoundQuery(/*radio_on=*/true),
              "+COPS: 0,0,\"Android\"\r+COPS: 0,1,\"Android\"\r+COPS: 0,2,\"310260\"\rOK");
    EXPECT_EQ(net.HandleOperatorSelection("?", /*radio_on=*/true), "+COPS: 0,2,310260\rOK");
}

TEST(NetworkStateTest, FormatsProfileAndClampedRawSignalStrength) {
    NetworkState net;
    EXPECT_EQ(net.FormatSignalStrengthLine(), "+CSQ: 12,4,90,120,80,120,4,90,100,10,30,7,200");

    net.SetSignalQuality(SignalQuality::kGreat);
    EXPECT_EQ(net.FormatSignalStrengthLine(), "+CSQ: 31,4,70,80,65,80,8,90,75,3,200,15,200");

    // Raw RSSI/BER mode clamps out-of-range values to 99 (unlike QEMU-now's && bug).
    net.SetRawSignalStrength(/*rssi=*/15, /*ber=*/2);
    EXPECT_EQ(net.FormatSignalStrengthLine(),
              "+CSQ: 15,2,-1,-1,-1,-1,-1,99,110,2147483647,2147483647,2147483647");

    net.SetRawSignalStrength(/*rssi=*/-5, /*ber=*/42);
    EXPECT_EQ(net.FormatSignalStrengthLine(),
              "+CSQ: 99,99,-1,-1,-1,-1,-1,99,2147483647,2147483647,2147483647,2147483647");
}

TEST(NetworkStateTest, HandlesCdmaShimsAndUnsolicitedRegistrationChanges) {
    NetworkState net;

    EXPECT_EQ(net.HandleCdmaShim("+CCSS?"), std::optional<std::string>("+CCSS: 1\rOK"));
    EXPECT_EQ(net.HandleCdmaShim("+CCSS=0"), std::optional<std::string>("+CCSS: 0\rOK"));
    EXPECT_EQ(net.HandleCdmaShim("+CCSS=2"), std::optional<std::string>("ERROR: BAD COMMAND"));
    EXPECT_EQ(net.HandleCdmaShim("+CCSS=abc"), std::optional<std::string>("ERROR: BAD COMMAND"));
    EXPECT_EQ(net.HandleCdmaShim("+WRMP?"), std::optional<std::string>("+WRMP: 2\rOK"));
    EXPECT_EQ(net.HandleCdmaShim("+WRMP=1"), std::optional<std::string>("OK"));
    EXPECT_EQ(net.HandleCdmaShim("+WRMP?"), std::optional<std::string>("+WRMP: 1\rOK"));
    EXPECT_EQ(net.HandleCdmaShim("+WRMP=3"), std::optional<std::string>("ERROR: BAD COMMAND"));
    EXPECT_EQ(net.HandleCdmaShim("+WRMP=-1"), std::optional<std::string>("ERROR: BAD COMMAND"));
    EXPECT_EQ(net.HandleCdmaShim("+WPRL?"), std::optional<std::string>("+WPRL: 0\rOK"));
    EXPECT_EQ(net.HandleCdmaShim("+WSOS=?"), std::optional<std::string>("+WSOS: 0\rOK"));
    EXPECT_EQ(net.HandleCdmaShim("+WSOS=0"), std::optional<std::string>("ERROR"));
    EXPECT_EQ(net.HandleCdmaShim("+WNAM"), std::nullopt);

    EXPECT_EQ(net.SetVoiceRegistration(RegistrationState::kRoaming),
              std::optional<std::string>("+CREG: 5, \"0003\", \"005b\"\r"));
    EXPECT_EQ(net.HandleVoiceRegistration("=1", nullptr), "OK");
    EXPECT_EQ(net.SetVoiceRegistration(RegistrationState::kHome),
              std::optional<std::string>("+CREG: 1\r"));
    EXPECT_EQ(net.HandleVoiceRegistration("=0", nullptr), "OK");
    EXPECT_EQ(net.SetVoiceRegistration(RegistrationState::kRoaming), std::nullopt);

    // data_mode_ defaults to 2 -> 4-comma +CGREG with mode, stat, lac, cid, act.
    EXPECT_EQ(net.SetDataRegistration(RegistrationState::kRoaming,
                                      /*phys_channel_cfg_enabled=*/false),
              std::optional<std::string>("+CGREG: 2,5,\"0003\",\"005b\",\"000e\"\r"));
    // data_mode_ == 1 -> compact +CGREG: <n>,<stat>.
    EXPECT_EQ(net.HandleDataRegistration("=1", /*phys_channel_cfg_enabled=*/false, nullptr), "OK");
    EXPECT_EQ(net.SetDataRegistration(RegistrationState::kHome, /*phys_channel_cfg_enabled=*/false),
              std::optional<std::string>("+CGREG: 1,1\r"));
    // data_mode_ == 0 -> unsolicited reporting suppressed.
    EXPECT_EQ(net.HandleDataRegistration("=0", /*phys_channel_cfg_enabled=*/false, nullptr), "OK");
    EXPECT_EQ(net.SetDataRegistration(RegistrationState::kRoaming,
                                      /*phys_channel_cfg_enabled=*/false),
              std::nullopt);
}

}  // namespace
}  // namespace goldfish::legacy
