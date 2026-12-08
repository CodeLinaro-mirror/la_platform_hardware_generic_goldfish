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

#include "goldfish/legacy/at_framer.h"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "gtest/gtest.h"

namespace goldfish::legacy {
namespace {

TEST(AtFramerTest, SplitsLinesAcrossChunkBoundariesAndCrLf) {
    AtFramer framer;
    std::vector<std::string> commands;
    auto on_cmd = [&](const std::string_view line) -> std::optional<std::string> {
        commands.emplace_back(line);
        return std::string("OK");
    };
    auto on_pdu = [&](const std::string_view /*pdu*/) -> std::optional<std::string> {
        return std::string("UNEXPECTED");
    };

    EXPECT_EQ(framer.Feed("ATE0", on_cmd, on_pdu), "");
    EXPECT_EQ(framer.Feed("Q0V1\r\n\r\nATS0=0\nAT+CFUN?\r", on_cmd, on_pdu), "OK\rOK\rOK\r");
    ASSERT_EQ(commands.size(), 3U);
    EXPECT_EQ(commands[0], "ATE0Q0V1");
    EXPECT_EQ(commands[1], "ATS0=0");
    EXPECT_EQ(commands[2], "AT+CFUN?");
}

TEST(AtFramerTest, SuppressesOutputWhenCommandHandlerReturnsNullopt) {
    AtFramer framer;
    auto on_cmd = [](const std::string_view line) -> std::optional<std::string> {
        if (line == "AT") {
            return std::nullopt;
        }
        return std::string("OK");
    };
    auto on_pdu = [](const std::string_view /*pdu*/) -> std::optional<std::string> {
        return std::nullopt;
    };

    EXPECT_EQ(framer.Feed("AT\rATE0Q0V1\r", on_cmd, on_pdu), "OK\r");
}

TEST(AtFramerTest, HandlesSmsPromptCtrlZAndCoalescedPdu) {
    AtFramer framer;
    std::vector<std::string> pdus;
    auto on_cmd = [](const std::string_view line) -> std::optional<std::string> {
        if (line == "AT+CMGS=4") {
            return std::string("> ");
        }
        return std::string("OK");
    };
    auto on_pdu = [&](const std::string_view pdu) -> std::optional<std::string> {
        pdus.emplace_back(pdu);
        return std::string("+CMGS: 0\rOK");
    };

    // Prompt and PDU delivered in one coalesced buffer, followed by a normal command.
    const std::string input = std::string("AT+CMGS=4\r00010203") + '\x1A' + "ATE0Q0V1\r";
    EXPECT_EQ(framer.Feed(input, on_cmd, on_pdu), "> \r+CMGS: 0\rOK\rOK\r");
    EXPECT_FALSE(framer.IsInSmsMode());
    ASSERT_EQ(pdus.size(), 1U);
    EXPECT_EQ(pdus[0], "00010203");

    // CRLF before the PDU must not prepend LF to the SMS payload.
    const std::string crlf_input = std::string("AT+CMGS=4\r\nAABBCCDD") + '\x1A';
    EXPECT_EQ(framer.Feed(crlf_input, on_cmd, on_pdu), "> \r+CMGS: 0\rOK\r");
    ASSERT_EQ(pdus.size(), 2U);
    EXPECT_EQ(pdus[1], "AABBCCDD");
}

TEST(AtFramerTest, CancelsSmsModeOnEscape) {
    AtFramer framer;
    bool pdu_called = false;
    auto on_cmd = [](const std::string_view /*line*/) -> std::optional<std::string> {
        return std::string("> ");
    };
    auto on_pdu = [&](const std::string_view /*pdu*/) -> std::optional<std::string> {
        pdu_called = true;
        return std::string("UNEXPECTED");
    };

    EXPECT_EQ(framer.Feed("AT+CMGS=4\r", on_cmd, on_pdu), "> \r");
    EXPECT_TRUE(framer.IsInSmsMode());

    const std::string cancel = std::string("0011") + '\x1B';
    EXPECT_EQ(framer.Feed(cancel, on_cmd, on_pdu), "OK\r");
    EXPECT_FALSE(framer.IsInSmsMode());
    EXPECT_FALSE(pdu_called);
}

TEST(AtFramerTest, DiscardsOverlongLineAndRecoversOnNextLine) {
    AtFramer framer;
    std::vector<std::string> commands;
    auto on_cmd = [&](const std::string_view line) -> std::optional<std::string> {
        commands.emplace_back(line);
        return std::string("OK");
    };
    auto on_pdu = [](const std::string_view /*pdu*/) -> std::optional<std::string> {
        return std::nullopt;
    };

    // An overlong line whose tail looks like a valid command must not execute that tail.
    const std::string overlong =
            std::string(AtFramer::kMaxLineBytes + 16U, 'A') + "AT+CFUN=0\rATE0Q0V1\r";
    EXPECT_EQ(framer.Feed(overlong, on_cmd, on_pdu), "ERROR\rOK\r");
    ASSERT_EQ(commands.size(), 1U);
    EXPECT_EQ(commands[0], "ATE0Q0V1");
}

TEST(AtFramerTest, KeepsDiscardingOverlongLineAcrossFeedCalls) {
    AtFramer framer;
    std::vector<std::string> commands;
    auto on_cmd = [&](const std::string_view line) -> std::optional<std::string> {
        commands.emplace_back(line);
        return std::string("OK");
    };
    auto on_pdu = [](const std::string_view /*pdu*/) -> std::optional<std::string> {
        return std::nullopt;
    };

    // The overflow is reported once, in the write that passes the cap.
    EXPECT_EQ(framer.Feed(std::string(AtFramer::kMaxLineBytes + 16U, 'A'), on_cmd, on_pdu),
              "ERROR\r");
    // The rest of that line arrives in a later write and must not run as a command.
    EXPECT_EQ(framer.Feed("AT+CFUN=0\rATE0Q0V1\r", on_cmd, on_pdu), "OK\r");
    ASSERT_EQ(commands.size(), 1U);
    EXPECT_EQ(commands[0], "ATE0Q0V1");
}

TEST(AtFramerTest, DiscardsOverlongSmsPduAndRecoversAfterCtrlZ) {
    AtFramer framer;
    std::vector<std::string> commands;
    bool pdu_called = false;
    auto on_cmd = [&](const std::string_view line) -> std::optional<std::string> {
        commands.emplace_back(line);
        if (line == "AT+CMGS=9999") {
            return std::string("> ");
        }
        return std::string("OK");
    };
    auto on_pdu = [&](const std::string_view /*pdu*/) -> std::optional<std::string> {
        pdu_called = true;
        return std::string("UNEXPECTED");
    };

    const std::string input = "AT+CMGS=9999\r" + std::string(AtFramer::kMaxLineBytes + 8U, 'F') +
                              '\x1A' + "AT+CFUN?\r";
    EXPECT_EQ(framer.Feed(input, on_cmd, on_pdu), "> \rERROR\rOK\r");
    EXPECT_FALSE(framer.IsInSmsMode());
    EXPECT_FALSE(pdu_called);
    ASSERT_EQ(commands.size(), 2U);
    EXPECT_EQ(commands[1], "AT+CFUN?");
}

TEST(AtFramerTest, ResetClearsPartialLineAndSmsMode) {
    AtFramer framer;
    std::vector<std::string> commands;
    auto on_cmd = [&](const std::string_view line) -> std::optional<std::string> {
        commands.emplace_back(line);
        if (line == "AT+CMGS=4") {
            return std::string("> ");
        }
        return std::string("OK");
    };
    auto on_pdu = [](const std::string_view /*pdu*/) -> std::optional<std::string> {
        return std::string("UNEXPECTED");
    };

    EXPECT_EQ(framer.Feed("AT+CMGS=4\r0011", on_cmd, on_pdu), "> \r");
    EXPECT_TRUE(framer.IsInSmsMode());

    framer.Reset();
    EXPECT_FALSE(framer.IsInSmsMode());
    EXPECT_EQ(framer.Feed("ATE0Q0V1\r", on_cmd, on_pdu), "OK\r");
    ASSERT_EQ(commands.size(), 2U);
    EXPECT_EQ(commands[1], "ATE0Q0V1");
}

}  // namespace
}  // namespace goldfish::legacy
