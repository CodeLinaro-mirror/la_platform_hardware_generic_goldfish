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

#include "absl/log/log.h"

namespace goldfish::legacy {
namespace {

constexpr char kCtrlZ = 0x1A;
constexpr char kEsc = 0x1B;
constexpr int kLogPeriodSeconds = 10;

}  // namespace

std::string AtFramer::Feed(const std::string_view data, const CommandHandler on_command,
                           const SmsPduHandler on_sms_pdu) {
    std::string output;
    for (const char ch : data) {
        if (in_sms_mode_) {
            FeedSmsByte(ch, on_sms_pdu, output);
        } else {
            FeedCommandByte(ch, on_command, output);
        }
    }
    return output;
}

void AtFramer::FeedSmsByte(const char ch, const SmsPduHandler on_sms_pdu, std::string& output) {
    if (skip_next_lf_) {
        skip_next_lf_ = false;
        if (ch == '\n') {
            return;
        }
    }
    if (discarding_) {
        if (ch == kCtrlZ || ch == kEsc) {
            discarding_ = false;
            in_sms_mode_ = false;
        }
        return;
    }
    if (ch == kCtrlZ) {
        in_sms_mode_ = false;
        const std::string pdu = std::move(buffer_);
        buffer_.clear();
        if (std::optional<std::string> reply = on_sms_pdu(pdu); reply.has_value()) {
            output.append(*reply);
            output.push_back('\r');
        }
        return;
    }
    if (ch == kEsc) {
        in_sms_mode_ = false;
        buffer_.clear();
        output.append("OK\r");
        return;
    }
    if (buffer_.size() >= kMaxLineBytes) {
        LOG_EVERY_N_SEC(WARNING, kLogPeriodSeconds)
                << "LegacyModem: SMS PDU exceeded " << kMaxLineBytes
                << " bytes; discarding until Ctrl-Z or ESC.";
        buffer_.clear();
        discarding_ = true;
        output.append("ERROR\r");
        return;
    }
    buffer_.push_back(ch);
}

void AtFramer::FeedCommandByte(const char ch, const CommandHandler on_command,
                               std::string& output) {
    if (discarding_) {
        if (ch == '\r' || ch == '\n') {
            discarding_ = false;
        }
        return;
    }
    if (ch == '\r' || ch == '\n') {
        if (buffer_.empty()) {
            return;
        }
        const std::string line = std::move(buffer_);
        buffer_.clear();
        std::optional<std::string> reply = on_command(line);
        if (!reply.has_value()) {
            return;
        }
        if (*reply == kSmsPrompt) {
            in_sms_mode_ = true;
            skip_next_lf_ = (ch == '\r');
        }
        output.append(*reply);
        output.push_back('\r');
        return;
    }
    if (buffer_.size() >= kMaxLineBytes) {
        LOG_EVERY_N_SEC(WARNING, kLogPeriodSeconds)
                << "LegacyModem: AT command line exceeded " << kMaxLineBytes
                << " bytes; discarding until end of line.";
        buffer_.clear();
        discarding_ = true;
        output.append("ERROR\r");
        return;
    }
    buffer_.push_back(ch);
}

void AtFramer::Reset() {
    buffer_.clear();
    in_sms_mode_ = false;
    skip_next_lf_ = false;
    discarding_ = false;
}

}  // namespace goldfish::legacy
