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

#include "sim_card.h"

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "absl/strings/match.h"
#include "gtest/gtest.h"

#include "goldfish/parsing/hexbin.h"

namespace goldfish::legacy {
namespace {

using parsing::HexToBin;

TEST(SimCardTest, ReportsReadyAndAbsentStatusAndImsi) {
    SimCard ready_sim(/*present=*/true, /*base_port=*/5554);
    EXPECT_EQ(ready_sim.HandlePinQuery(), "+CPIN: READY\rOK");
    bool ok = false;
    EXPECT_EQ(ready_sim.HandleImsi(&ok), "310260000000000\rOK");
    EXPECT_TRUE(ok);

    SimCard absent_sim(/*present=*/false, /*base_port=*/5554);
    EXPECT_EQ(absent_sim.HandlePinQuery(), "+CPIN: ABSENT\rOK");
    ok = true;
    EXPECT_EQ(absent_sim.HandleImsi(&ok), "+CME ERROR: 10");
    EXPECT_FALSE(ok);
}

TEST(SimCardTest, PinAndPukLockoutAndRecovery) {
    SimCard sim(/*present=*/true, /*base_port=*/5554);

    // Unexpected single PIN while already READY.
    EXPECT_EQ(sim.HandlePinCommand("1234"), "+CME ERROR: BAD FORMAT");
    // Wrong old PIN on PIN change.
    EXPECT_EQ(sim.HandlePinCommand("9999,1234"), "+CME ERROR: BAD FORMAT");
    // Valid PIN change returns "+CPIN: READY" for legacy singleline parsing.
    EXPECT_EQ(sim.HandlePinCommand("0000,1234"), "+CPIN: READY\rOK");

    // Lock with PIN and fail 3 times to enter PUK state.
    sim.SetStatus(SimStatus::kPin);
    EXPECT_EQ(sim.HandlePinQuery(), "+CPIN: SIM PIN\rOK");
    EXPECT_EQ(sim.HandlePinCommand("0000"), "+CME ERROR: 16");
    EXPECT_EQ(sim.HandlePinCommand("0000"), "+CME ERROR: 16");
    EXPECT_EQ(sim.HandlePinCommand("0000"), "+CME ERROR: 12");
    EXPECT_EQ(sim.status(), SimStatus::kPuk);
    EXPECT_EQ(sim.HandlePinQuery(), "+CPIN: SIM PUK\rOK");

    // Unlock with PUK + new PIN.
    EXPECT_EQ(sim.HandlePinCommand("12345678,5678"), "+CPIN: READY\rOK");
    EXPECT_EQ(sim.status(), SimStatus::kReady);

    // Verify new PIN works after locking again.
    sim.SetStatus(SimStatus::kPin);
    EXPECT_EQ(sim.HandlePinCommand("5678"), "+CPIN: READY\rOK");
}

TEST(SimCardTest, ExhaustingPukRetriesMarksSimAbsent) {
    SimCard sim(/*present=*/true, /*base_port=*/5554);
    sim.SetStatus(SimStatus::kPuk);

    for (int i = 0; i < 5; ++i) {
        EXPECT_EQ(sim.HandlePinCommand("00000000,1234"), "+CME ERROR: 16");
        EXPECT_EQ(sim.status(), SimStatus::kPuk);
    }
    EXPECT_EQ(sim.HandlePinCommand("00000000,1234"), "+CME ERROR: 10");
    EXPECT_EQ(sim.status(), SimStatus::kAbsent);
    EXPECT_EQ(sim.HandlePinQuery(), "+CPIN: ABSENT\rOK");
}

TEST(SimCardTest, ReturnsGsm1111GetResponseHeadersForAllBootFiles) {
    SimCard sim(/*present=*/true, /*base_port=*/5554);

    struct ExpectedEf {
        int fid;
        uint16_t size;
        uint8_t structure;
        uint8_t rec_len;
    };
    constexpr std::array<ExpectedEf, 13U> kExpected = {{
        {0x2FE2, 10U, 0U, 0U},
        {0x6FAD, 4U, 0U, 0U},
        {0x6F40, 128U, 1U, 32U},
        {0x6FC9, 8U, 1U, 4U},
        {0x6FC7, 64U, 1U, 32U},
        {0x6FCA, 10U, 1U, 5U},
        {0x6F11, 1U, 0U, 0U},
        {0x6F13, 1U, 0U, 0U},
        {0x6F14, 20U, 0U, 0U},
        {0x6FC5, 240U, 1U, 24U},
        {0x6F38, 15U, 0U, 0U},
        {0x6F16, 2U, 0U, 0U},
        {0x6F7B, 15U, 0U, 0U},
    }};

    for (const ExpectedEf& ef : kExpected) {
        const std::string resp = sim.HandleCrsm("192," + std::to_string(ef.fid) + ",0,0,15");
        constexpr std::string_view kPrefix = "+CRSM: 144,0,";
        constexpr std::string_view kSuffix = "\rOK";
        ASSERT_TRUE(absl::StartsWith(resp, kPrefix)) << "fid=" << ef.fid << " resp=" << resp;
        ASSERT_TRUE(absl::EndsWith(resp, kSuffix)) << "fid=" << ef.fid << " resp=" << resp;

        const std::string_view hex = std::string_view(resp).substr(
                kPrefix.size(), resp.size() - kPrefix.size() - kSuffix.size());
        const std::optional<std::vector<uint8_t>> bytes = HexToBin(hex);
        ASSERT_TRUE(bytes.has_value()) << "hex=" << hex;
        ASSERT_EQ(bytes->size(), 15U) << "fid=" << ef.fid;
        EXPECT_EQ((*bytes)[6], 0x04U) << "byte 6 must be TYPE_EF (GSM 11.11)";
        EXPECT_EQ((static_cast<uint16_t>((*bytes)[2]) << 8U) | (*bytes)[3], ef.size);
        EXPECT_EQ((static_cast<uint16_t>((*bytes)[4]) << 8U) | (*bytes)[5], ef.fid);
        EXPECT_EQ((*bytes)[13], ef.structure);
        EXPECT_EQ((*bytes)[14], ef.rec_len);
    }

    EXPECT_EQ(sim.HandleCrsm("192,28486,0,0,15"), "+CRSM: 148,4\rOK");
    EXPECT_EQ(sim.HandleCrsm("192,28621,0,0,15"), "+CRSM: 148,4\rOK");
    EXPECT_EQ(sim.HandleCrsm("192,12037,0,0,15"), "ERROR: BAD COMMAND");
}

TEST(SimCardTest, ReadsAndUpdatesElementaryFilesAndSynthesizesMsisdnFromPort) {
    SimCard sim(/*present=*/true, /*base_port=*/5556);

    EXPECT_EQ(sim.HandleCrsm("176,12258,0,0,10"), "+CRSM: 144,0,98101430121181157002\rOK");
    EXPECT_EQ(sim.HandleCrsm("176,28589,0,0,4"), "+CRSM: 144,0,00000003\rOK");
    EXPECT_EQ(sim.HandleCrsm("176,28433,0,0,1"), "+CRSM: 144,0,55\rOK");

    // MSISDN for base_port 5556 -> +15555215556 -> BCD 5155255155f6 with length 07, TON 91.
    EXPECT_EQ(sim.HandleCrsm("178,28480,1,4,32"),
              "+CRSM: 144,0,ffffffffffffffffffffffffffffffffffff07915155255155f6ffffffffffff\rOK");
    // Out-of-range record rejected.
    EXPECT_EQ(sim.HandleCrsm("178,28480,2,4,32"), "ERROR: BAD COMMAND");

    // Mutable EF_FPLMN (214, 28539).
    EXPECT_EQ(sim.HandleCrsm("214,28539,0,0,15,130062ffffffffffffffffffffffff"),
              "+CRSM: 144,0\rOK");
    EXPECT_EQ(sim.HandleCrsm("176,28539,0,0,15"),
              "+CRSM: 144,0,130062ffffffffffffffffffffffff\rOK");

    // Mutable EF_MBDN (220, 28615) -- also satisfies API 30 UPDATE RECORD gate.
    EXPECT_EQ(sim.HandleCrsm("178,28615,1,4,32"),
              "+CRSM: 144,0,566f6963656d61696cffffffffffffffffff07915155125740f9ffffffffffff\rOK");
    const std::string new_mbdn(64U, 'f');
    EXPECT_EQ(sim.HandleCrsm("220,28615,1,4,32," + new_mbdn), "+CRSM: 144,0\rOK");
    EXPECT_EQ(sim.HandleCrsm("178,28615,1,4,32"), "+CRSM: 144,0," + new_mbdn + "\rOK");

    // EF_PNN (178, 28613) exercises 7-bit packed network name encoding.
    EXPECT_EQ(sim.HandleCrsm("178,28613,1,4,24"),
              "+CRSM: 144,0,430887413759fe4e9301ffffffffffffffffffffffffffff\rOK");

    // Non-writable EF_MSISDN update rejected.
    EXPECT_EQ(sim.HandleCrsm("220,28480,1,4,32," + new_mbdn), "ERROR: BAD COMMAND");
    // STATUS command before any logical channel SELECT.
    EXPECT_EQ(sim.HandleCrsm("242,0,0,0,0"), "+CRSM: 144,0,\rOK");
    EXPECT_EQ(sim.HandleCrsm("242,28589,0,0,15"), "ERROR: BAD COMMAND");
}

TEST(SimCardTest, HandlesGsmAuthAndCarrierRestrictions) {
    SimCard sim(/*present=*/true, /*base_port=*/5554);

    EXPECT_EQ(sim.HandleCsim("29, \"0088008011abcdefghijklmnopq00\""),
              "+CSIM:24, \"BGFiY2QIZWZnaGlqa2w=0900\"\rOK");
    EXPECT_EQ(sim.HandleCsim("10, \"00a4040000\""), "+CSIM:4, \"6D06\"\rOK");

    EXPECT_EQ(sim.HandleCarrierRestrictions("0,0"), "+CRRSTR: OK\rOK");
    EXPECT_FALSE(sim.IsCarrierRestricted());
    EXPECT_EQ(sim.HandlePinQuery(), "+CPIN: READY\rOK");

    EXPECT_EQ(sim.HandleCarrierRestrictions("1,0"), "+CRRSTR: OK\rOK");
    EXPECT_TRUE(sim.IsCarrierRestricted());
    EXPECT_EQ(sim.HandlePinQuery(), "+CPIN: RESTRICTED\rOK");
}

TEST(SimCardTest, CarrierRestrictionsOnlyMaskReadySimStatus) {
    SimCard sim(/*present=*/false, /*base_port=*/5554);
    EXPECT_EQ(sim.HandleCarrierRestrictions("1,0"), "+CRRSTR: OK\rOK");
    EXPECT_EQ(sim.HandlePinQuery(), "+CPIN: ABSENT\rOK");

    sim.SetStatus(SimStatus::kPin);
    EXPECT_EQ(sim.HandlePinQuery(), "+CPIN: SIM PIN\rOK");

    sim.SetStatus(SimStatus::kPuk);
    EXPECT_EQ(sim.HandlePinQuery(), "+CPIN: SIM PUK\rOK");

    sim.SetStatus(SimStatus::kNotReady);
    EXPECT_EQ(sim.HandlePinQuery(), "+CME ERROR: 14");

    sim.SetStatus(SimStatus::kReady);
    EXPECT_EQ(sim.HandlePinQuery(), "+CPIN: RESTRICTED\rOK");
}

TEST(SimCardTest, HandlesLogicalChannelsAraMRulesSelectAndStatus) {
    SimCard sim(/*present=*/true, /*base_port=*/5554);

    EXPECT_EQ(sim.HandleOpenLogicalChannel("A00000015141434C00"), "1\rOK");
    const std::string rules = sim.HandleTransmitLogicalChannel("1,10,80caff4000");
    EXPECT_TRUE(absl::StartsWith(rules, "+CGLA: 144,0,FF40")) << rules;
    EXPECT_TRUE(absl::EndsWith(rules, "\rOK")) << rules;
    EXPECT_EQ(rules,
              "+CGLA: 144,0,FF403EE23CE12EC11461ED377E85D386A8DFEE6B864BD85B0BFAA5AF81"
              "CA16616E64726F69642E636172726965726170692E637473E30ADB080000000000000000\rOK");

    // SELECT EF_ICCID, READ BINARY, STATUS, and CRSM STATUS reflect last FCP.
    EXPECT_EQ(sim.HandleTransmitLogicalChannel("1,14,00a40004022fe2"),
              "+CGLA: 144,0,620483022fe2\rOK");
    EXPECT_EQ(sim.HandleTransmitLogicalChannel("1,10,00b000000a"),
              "+CGLA: 144,0,98101430121181157002\rOK");
    EXPECT_EQ(sim.HandleTransmitLogicalChannel("1,10,80f2000000"), "+CGLA: 144,0,620483022fe2\rOK");
    EXPECT_EQ(sim.HandleCrsm("242,0,0,0,0"), "+CRSM: 144,0,620483022fe2\rOK");

    // ISO 7816-4 SW1/SW2 responses for unknown FID, out-of-range READ BINARY,
    // non-ARA-M GET DATA, and unsupported INS always include a third `""` field
    // so API 26-29 guest RILs initialize `RIL_SIM_IO_Response::simResponse`.
    EXPECT_EQ(sim.HandleTransmitLogicalChannel("1,14,00a40004029999"), "+CGLA: 106,130,\"\"\rOK");
    EXPECT_EQ(sim.HandleTransmitLogicalChannel("1,10,00b000ff0a"), "+CGLA: 106,134,\"\"\rOK");
    EXPECT_EQ(sim.HandleTransmitLogicalChannel("0,10,80caff4000"), "+CGLA: 106,134,\"\"\rOK");
    EXPECT_EQ(sim.HandleTransmitLogicalChannel("0,10,00b000000a"), "+CGLA: 106,130,\"\"\rOK");
    EXPECT_EQ(sim.HandleTransmitLogicalChannel("1,10,0099000000"), "+CGLA: 110,0,\"\"\rOK");

    // Unopened channel, close, and double close.
    EXPECT_EQ(sim.HandleTransmitLogicalChannel("2,10,80caff4000"), "+CME ERROR: 21");
    EXPECT_EQ(sim.HandleCloseLogicalChannel("1"), "+CCHC\rOK");
    EXPECT_EQ(sim.HandleCloseLogicalChannel("1"), "+CME ERROR: 21");
    EXPECT_EQ(sim.HandleCloseLogicalChannel("0"), "+CME ERROR: 21");
}

TEST(SimCardTest, SelectWithNoDataReturnsStatusOnlyAndChannelsDefaultToMf) {
    SimCard sim(/*present=*/true, /*base_port=*/5554);

    EXPECT_EQ(sim.HandleOpenLogicalChannel("A00000015144414300"), "1\rOK");
    EXPECT_EQ(sim.HandleTransmitLogicalChannel("1,10,80f2000000"), "+CGLA: 144,0,620483023f00\rOK");

    EXPECT_EQ(sim.HandleTransmitLogicalChannel("1,14,00a4000c022fe2"), "+CGLA: 144,0,\"\"\rOK");
    EXPECT_EQ(sim.HandleCrsm("242,0,0,0,0"), "+CRSM: 144,0,620483022fe2\rOK");
    EXPECT_EQ(sim.HandleTransmitLogicalChannel("0,14,00a4000c023f00"), "+CGLA: 144,0,\"\"\rOK");
    EXPECT_EQ(sim.HandleTransmitLogicalChannel("0,10,80f2000000"), "+CGLA: 144,0,620483023f00\rOK");
}

TEST(SimCardTest, StatusRejectsInvalidClassAndP1) {
    SimCard sim(/*present=*/true, /*base_port=*/5554);
    EXPECT_EQ(sim.HandleOpenLogicalChannel("A00000015144414300"), "1\rOK");

    EXPECT_EQ(sim.HandleTransmitLogicalChannel("1,10,81f2ff0000"), "+CGLA: 106,134,\"\"\rOK");
    EXPECT_EQ(sim.HandleTransmitLogicalChannel("1,10,fff2000000"), "+CGLA: 110,0,\"\"\rOK");
}

TEST(SimCardTest, ManagesLogicalChannelsViaApduAndEnforcesChannelLimit) {
    SimCard sim(/*present=*/true, /*base_port=*/5554);

    // Open channel 1 via MANAGE CHANNEL (0x70) and verify it defaults to MF.
    EXPECT_EQ(sim.HandleTransmitLogicalChannel("0,10,0070000000"), "+CGLA: 144,0,01\rOK");
    EXPECT_EQ(sim.HandleTransmitLogicalChannel("1,10,80f2000000"), "+CGLA: 144,0,620483023f00\rOK");

    // Close channel 1 via MANAGE CHANNEL; double close and basic channel close fail.
    EXPECT_EQ(sim.HandleTransmitLogicalChannel("0,10,0070800100"), "+CGLA: 144,0,\"\"\rOK");
    EXPECT_EQ(sim.HandleTransmitLogicalChannel("0,10,0070800100"), "+CME ERROR: 21");
    EXPECT_EQ(sim.HandleTransmitLogicalChannel("0,10,0070800000"), "+CME ERROR: 21");

    // Open all 15 logical channels (1..15) and verify exhaustion on both +CCHO and MANAGE CHANNEL.
    for (size_t ch = 1U; ch < SimCard::kMaxLogicalChannels; ++ch) {
        EXPECT_EQ(sim.HandleOpenLogicalChannel("A00000015144414300"), std::to_string(ch) + "\rOK");
    }
    EXPECT_EQ(sim.HandleOpenLogicalChannel("A00000015144414300"), "+CME ERROR: 7");
    EXPECT_EQ(sim.HandleTransmitLogicalChannel("0,10,0070000000"), "+CME ERROR: 7");
}

TEST(SimCardTest, RejectsMalformedSimCommandsWithoutAborting) {
    SimCard sim(/*present=*/true, /*base_port=*/5554);

    // Includes the exact truncated CRSM input that aborts the Cuttlefish simulator.
    EXPECT_EQ(sim.HandleCrsm("176"), "ERROR: BAD COMMAND");
    EXPECT_EQ(sim.HandleCrsm("abc,12258,0,0,10"), "ERROR: BAD COMMAND");
    EXPECT_EQ(sim.HandleCrsm("176,12258,0,0,999"), "ERROR: BAD COMMAND");
    EXPECT_EQ(sim.HandleCrsm("176,12258,256,0,10"), "ERROR: BAD COMMAND");
    EXPECT_EQ(sim.HandleCrsm("176,12258,0,256,10"), "ERROR: BAD COMMAND");
    EXPECT_EQ(sim.HandleCrsm("214,28539,256,0,1,ff"), "ERROR: BAD COMMAND");
    EXPECT_EQ(sim.HandleCrsm("214,28539,0,256,1,ff"), "ERROR: BAD COMMAND");
    EXPECT_EQ(sim.HandleCrsm("214,28539,0,0,15,not_hex"), "ERROR: BAD COMMAND");
    EXPECT_EQ(sim.HandleCsim("bad"), "+CSIM:4, \"6D06\"\rOK");
    EXPECT_EQ(sim.HandleCarrierRestrictions("bad"), "ERROR: BAD COMMAND");
    EXPECT_EQ(sim.HandleOpenLogicalChannel(""), "+CME ERROR: 21");
    EXPECT_EQ(sim.HandleCloseLogicalChannel("abc"), "+CME ERROR: 21");
    EXPECT_EQ(sim.HandleTransmitLogicalChannel("1,abc,deadbeef"), "+CME ERROR: 21");
}

TEST(SimCardTest, RejectsOffsetsLengthsAndChannelsOutOfRange) {
    SimCard sim(/*present=*/true, /*base_port=*/5554);

    // READ BINARY and UPDATE BINARY: the offset alone, and the offset plus the length, stay
    // inside the file (EF_ICCID has 10 bytes, EF_FPLMN 15).
    EXPECT_EQ(sim.HandleCrsm("176,12258,0,11,1"), "ERROR: BAD COMMAND");
    EXPECT_EQ(sim.HandleCrsm("214,28539,0,16,1,ff"), "ERROR: BAD COMMAND");
    EXPECT_EQ(sim.HandleCrsm("214,28539,0,0,16,ffffffffffffffffffffffffffffffff"),
              "ERROR: BAD COMMAND");
    EXPECT_EQ(sim.HandleCrsm("176,28539,0,0,15"),
              "+CRSM: 144,0,ffffffffffffffffffffffffffffff\rOK");

    // Channel numbers end at kMaxLogicalChannels - 1, also in P2 of MANAGE CHANNEL close.
    EXPECT_EQ(sim.HandleCloseLogicalChannel("16"), "+CME ERROR: 21");
    EXPECT_EQ(sim.HandleTransmitLogicalChannel("16,10,80caff4000"), "+CME ERROR: 21");
    EXPECT_EQ(sim.HandleTransmitLogicalChannel("0,10,0070801000"), "+CME ERROR: 21");

    // An APDU has four header bytes, and SELECT by file ID carries two data bytes.
    EXPECT_EQ(sim.HandleTransmitLogicalChannel("0,6,00a400"), "+CME ERROR: 21");
    EXPECT_EQ(sim.HandleTransmitLogicalChannel("0,10,00a4000402"), "+CGLA: 106,134,\"\"\rOK");
}

TEST(SimCardTest, PayloadLessCglaRepliesAlwaysIncludeEmptyQuotedThirdField) {
    SimCard sim(/*present=*/true, /*base_port=*/5554);

    // ARA-D channel opened during UiccCarrierPrivilegeRules init on API 28-30.
    EXPECT_EQ(sim.HandleOpenLogicalChannel("A00000015144414300"), "1\rOK");
    EXPECT_EQ(sim.HandleTransmitLogicalChannel("1,10,80caff4000"), "+CGLA: 106,134,\"\"\rOK");

    // Zero-length READ BINARY at EOF of EF_ICCID (10 bytes) must emit `""`, not
    // a bare trailing comma (`+CGLA: 144,0,`), which leaves `at_tok_hasmore()==0`.
    EXPECT_EQ(sim.HandleTransmitLogicalChannel("1,14,00a4000c022fe2"), "+CGLA: 144,0,\"\"\rOK");
    EXPECT_EQ(sim.HandleTransmitLogicalChannel("1,10,00b0000a00"), "+CGLA: 144,0,\"\"\rOK");

    // Wrong CLA on each supported instruction.
    EXPECT_EQ(sim.HandleTransmitLogicalChannel("1,10,00caff4000"), "+CGLA: 110,0,\"\"\rOK");
    EXPECT_EQ(sim.HandleTransmitLogicalChannel("1,14,80a40004022fe2"), "+CGLA: 110,0,\"\"\rOK");
    EXPECT_EQ(sim.HandleTransmitLogicalChannel("1,10,80b000000a"), "+CGLA: 110,0,\"\"\rOK");
    EXPECT_EQ(sim.HandleTransmitLogicalChannel("0,10,8070000000"), "+CGLA: 110,0,\"\"\rOK");
}

}  // namespace
}  // namespace goldfish::legacy
