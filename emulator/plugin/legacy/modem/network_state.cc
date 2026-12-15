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

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "absl/strings/ascii.h"
#include "absl/strings/match.h"
#include "absl/strings/str_format.h"
#include "absl/strings/str_split.h"

#include "at_parse_utils.h"
#include "goldfish/parsing/from_chars.h"

namespace goldfish::legacy {
namespace {

using parsing::FromChars;

constexpr int kIntMax = std::numeric_limits<int>::max();

// Legacy RIL technology indices supported in AT+CTEC (0=GSM, 1=WCDMA, 2=CDMA, 3=EVDO).
constexpr uint8_t kMinLegacyTech = 0U;
constexpr uint8_t kMaxLegacyTech = 3U;
// Each of the 4 priority bytes in AT+CTEC's preferred mask encodes bits 0..3.
constexpr uint32_t kValidTechMask = 0x0F0F0F0FU;

// 3GPP TS 27.007 +CSQ GSM RSSI/BER bounds and unknown sentinel.
constexpr uint8_t kMaxGsmRssi = 31U;
constexpr uint8_t kMaxGsmBer = 7U;
constexpr uint8_t kUnknownSignalValue = 99U;

// 13-field RIL_SignalStrength_v10 profiles:
// gw_rssi, gw_ber, cdma_dbm, cdma_ecio, evdo_dbm, evdo_ecio, evdo_snr,
// lte_rssi, lte_rsrp, lte_rsrq, lte_rssnr, lte_cqi, lte_ta.
constexpr std::array<std::array<int, 13U>, 5U> kSignalProfiles = {{
    {0, kUnknownSignalValue, 120, 160, 120, 160, 0, kUnknownSignalValue, 140, 20, -200, 0, kIntMax},
    {4, 4, 105, 140, 105, 140, 1, 90, 125, 16, -20, 3, 200},
    {12, 4, 90, 120, 80, 120, 4, 90, 100, 10, 30, 7, 200},
    {20, 4, 80, 100, 75, 100, 6, 90, 90, 6, 100, 11, 200},
    {kMaxGsmRssi, 4, 70, 80, 65, 80, 8, 90, 75, 3, 200, 15, 200},
}};

bool IsTechInMask(const uint32_t mask, const uint8_t tech) {
    return (mask & (0x01010101U << tech)) != 0U;
}

uint8_t ChooseTechFromMask(const uint32_t mask) {
    for (int byte = 3; byte >= 0; --byte) {
        const uint32_t nibble = (mask >> (byte * 8)) & 0x0FU;
        if (nibble != 0U) {
            return static_cast<uint8_t>(std::countr_zero(nibble));
        }
    }
    return kMinLegacyTech;
}

}  // namespace

std::string NetworkState::HandleTechnology(const std::string_view args) {
    if (args == "=?") {
        return "+CTEC: 0,1,2,3\rOK";
    }
    if (args == "?") {
        return absl::StrFormat("+CTEC: %u,%x\rOK", technology_, preferred_mask_);
    }
    if (!absl::StartsWith(args, "=")) {
        return "ERROR: BAD COMMAND";
    }

    const std::string_view body = args.substr(1U);
    const std::vector<std::string_view> parts = absl::StrSplit(body, ',');
    if (parts.empty() || parts.size() > 2U) {
        return "ERROR: BAD COMMAND";
    }

    const std::optional<uint8_t> new_tech =
            FromChars<uint8_t>(absl::StripAsciiWhitespace(parts[0]));
    if (!new_tech.has_value() || *new_tech > kMaxLegacyTech) {
        return "ERROR: BAD COMMAND";
    }

    uint8_t target_tech = *new_tech;
    if (parts.size() == 2U) {
        const std::string_view mask_text = StripQuotes(parts[1]);
        const std::optional<uint32_t> mask = FromChars<uint32_t>(mask_text, 16);
        if (!mask.has_value() || (*mask & kValidTechMask) == 0U) {
            return "ERROR: BAD COMMAND";
        }
        preferred_mask_ = *mask;
        if (!IsTechInMask(preferred_mask_, target_tech)) {
            target_tech = ChooseTechFromMask(preferred_mask_);
        }
    }

    if (target_tech == technology_) {
        return "+CTEC: DONE\rOK";
    }
    technology_ = target_tech;
    return absl::StrFormat("+CTEC: %u\rOK", technology_);
}

std::string NetworkState::HandleVoiceRegistration(const std::string_view args,
                                                  bool* const answered_query) {
    if (args == "=?") {
        return "+CREG: (0-2)\rOK";
    }
    if (args == "?") {
        if (answered_query != nullptr) {
            *answered_query = true;
        }
        const int stat = static_cast<int>(voice_state_);
        if (voice_mode_ == 2U) {
            return absl::StrFormat("+CREG: 2,%d, \"%04x\", \"%04x\"\rOK", stat, area_code_,
                                   cell_id_);
        }
        return absl::StrFormat("+CREG: %u,%d\rOK", voice_mode_, stat);
    }
    if (absl::StartsWith(args, "=")) {
        const std::optional<uint8_t> mode = FromChars<uint8_t>(args.substr(1U));
        if (mode.has_value() && *mode <= 2U) {
            voice_mode_ = *mode;
            return "OK";
        }
    }
    return "ERROR: BAD COMMAND";
}

std::string NetworkState::HandleDataRegistration(const std::string_view args,
                                                 const bool phys_channel_cfg_enabled,
                                                 bool* const answered_query) {
    if (args == "=?") {
        return "+CGREG: (0-2)\rOK";
    }
    if (args == "?") {
        if (answered_query != nullptr) {
            *answered_query = true;
        }
        const int stat = static_cast<int>(data_state_);
        const int net = static_cast<int>(EffectiveDataNetwork(phys_channel_cfg_enabled));
        return absl::StrFormat("+CGREG: %u,%d,\"%04x\",\"%04x\",\"%04x\"\rOK", data_mode_, stat,
                               area_code_, cell_id_, net);
    }
    if (absl::StartsWith(args, "=")) {
        const std::optional<uint8_t> mode = FromChars<uint8_t>(args.substr(1U));
        if (mode.has_value() && *mode <= 2U) {
            data_mode_ = *mode;
            return "OK";
        }
    }
    return "ERROR: BAD COMMAND";
}

std::string NetworkState::HandleOperatorCompoundQuery(const bool radio_on) {
    const OperatorInfo* const op = ActiveOperator(radio_on);
    if (op == nullptr) {
        return "+CME ERROR: 30";
    }
    cops_format_ = 2U;
    return absl::StrFormat("+COPS: %u,0,\"%s\"\r+COPS: %u,1,\"%s\"\r+COPS: %u,2,\"%s\"\rOK",
                           cops_selection_mode_, op->long_name, cops_selection_mode_,
                           op->short_name, cops_selection_mode_, op->numeric);
}

std::string NetworkState::HandleOperatorSelection(const std::string_view args,
                                                  const bool radio_on) {
    if (args == "=?") {
        return absl::StrFormat("+COPS: (1,\"%s\",\"%s\",\"%s\"), (1,\"%s\",\"%s\",\"%s\")\rOK",
                               operators_[0].long_name, operators_[0].short_name,
                               operators_[0].numeric, operators_[1].long_name,
                               operators_[1].short_name, operators_[1].numeric);
    }
    if (args == "?") {
        const OperatorInfo* const op = ActiveOperator(radio_on);
        if (op == nullptr) {
            return "+COPS: 0,0,0\rOK";
        }
        if (cops_format_ == 0U) {
            return absl::StrFormat("+COPS: %u,0,\"%s\"\rOK", cops_selection_mode_, op->long_name);
        }
        if (cops_format_ == 1U) {
            return absl::StrFormat("+COPS: %u,1,\"%s\"\rOK", cops_selection_mode_, op->short_name);
        }
        return absl::StrFormat("+COPS: %u,2,%s\rOK", cops_selection_mode_, op->numeric);
    }
    if (!absl::StartsWith(args, "=")) {
        return "ERROR: BAD COMMAND";
    }

    const std::vector<std::string_view> parts = absl::StrSplit(args.substr(1U), ',');
    if (parts.empty()) {
        return "ERROR: BAD COMMAND";
    }
    const std::optional<uint8_t> mode = FromChars<uint8_t>(absl::StripAsciiWhitespace(parts[0]));
    if (!mode.has_value()) {
        return "ERROR: BAD COMMAND";
    }

    switch (*mode) {
    case 0U:
        if (parts.size() != 1U) {
            return "ERROR: BAD COMMAND";
        }
        cops_selection_mode_ = 0U;
        if (voice_state_ == RegistrationState::kUnregistered) {
            voice_state_ = RegistrationState::kHome;
        }
        if (data_state_ == RegistrationState::kUnregistered) {
            data_state_ = RegistrationState::kHome;
        }
        return "OK";
    case 1U:
        return HandleManualOperatorSelection(parts);
    case 2U:
        if (parts.size() != 1U) {
            return "ERROR: BAD COMMAND";
        }
        cops_selection_mode_ = 2U;
        voice_state_ = RegistrationState::kUnregistered;
        data_state_ = RegistrationState::kUnregistered;
        return "OK";
    case 3U: {
        if (parts.size() != 2U) {
            return "ERROR: BAD COMMAND";
        }
        const std::optional<uint8_t> fmt = FromChars<uint8_t>(absl::StripAsciiWhitespace(parts[1]));
        if (!fmt.has_value() || *fmt > 2U) {
            return "ERROR: BAD COMMAND";
        }
        cops_format_ = *fmt;
        return "OK";
    }
    default:
        return "ERROR: BAD COMMAND";
    }
}

std::string NetworkState::HandleManualOperatorSelection(
        const std::span<const std::string_view> parts) {
    if (parts.size() < 3U) {
        return "ERROR: BAD COMMAND";
    }
    const std::optional<uint8_t> fmt = FromChars<uint8_t>(absl::StripAsciiWhitespace(parts[1]));
    if (!fmt.has_value() || *fmt > 2U) {
        return "ERROR: BAD COMMAND";
    }
    const std::string_view oper = StripQuotes(parts[2]);
    for (size_t i = 0U; i < operators_.size(); ++i) {
        const std::string& candidate =
                (*fmt == 0U) ? operators_[i].long_name
                             : ((*fmt == 1U) ? operators_[i].short_name : operators_[i].numeric);
        if (oper == candidate) {
            voice_state_ = (i == 0U) ? RegistrationState::kHome : RegistrationState::kRoaming;
            data_state_ = voice_state_;
            cops_selection_mode_ = 1U;
            cops_format_ = *fmt;
            return "OK";
        }
    }
    return "+CME ERROR: 30";
}

std::string NetworkState::FormatSignalStrengthLine() const {
    if (use_signal_profile_) {
        const size_t idx = static_cast<size_t>(signal_quality_);
        const size_t fallback = static_cast<size_t>(SignalQuality::kModerate);
        const std::array<int, 13U>& p =
                kSignalProfiles[idx < kSignalProfiles.size() ? idx : fallback];
        return absl::StrFormat("+CSQ: %d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d", p[0], p[1], p[2],
                               p[3], p[4], p[5], p[6], p[7], p[8], p[9], p[10], p[11], p[12]);
    }
    const int lte_rsrp =
            (raw_rssi_ <= kMaxGsmRssi) ? (140 - static_cast<int>(raw_rssi_) * 2) : kIntMax;
    return absl::StrFormat("+CSQ: %u,%u,-1,-1,-1,-1,-1,%u,%d,%d,%d,%d", raw_rssi_, raw_ber_,
                           kUnknownSignalValue, lte_rsrp, kIntMax, kIntMax, kIntMax);
}

std::optional<std::string> NetworkState::HandleCdmaShim(const std::string_view cmd) {
    if (cmd == "+CCSS?") {
        return absl::StrFormat("+CCSS: %u\rOK", cdma_sub_source_);
    }
    if (cmd == "+CCSS=?") {
        return std::string("+CCSS: (0-1)\rOK");
    }
    if (absl::StartsWith(cmd, "+CCSS=")) {
        const std::optional<uint8_t> val = FromChars<uint8_t>(cmd.substr(6U));
        if (val.has_value() && *val <= 1U) {
            cdma_sub_source_ = *val;
            return absl::StrFormat("+CCSS: %u\rOK", cdma_sub_source_);
        }
        return std::string("ERROR: BAD COMMAND");
    }
    if (cmd == "+WRMP?") {
        return absl::StrFormat("+WRMP: %u\rOK", cdma_roaming_pref_);
    }
    if (cmd == "+WRMP=?") {
        return std::string("+WRMP: (0-2)\rOK");
    }
    if (absl::StartsWith(cmd, "+WRMP=")) {
        const std::optional<uint8_t> val = FromChars<uint8_t>(cmd.substr(6U));
        if (val.has_value() && *val <= 2U) {
            cdma_roaming_pref_ = *val;
            return std::string("OK");
        }
        return std::string("ERROR: BAD COMMAND");
    }
    if (cmd == "+WPRL?") {
        return std::string("+WPRL: 0\rOK");
    }
    if (cmd == "+WSOS?" || cmd == "+WSOS=?") {
        return std::string("+WSOS: 0\rOK");
    }
    if (cmd == "+WSOS=0") {
        return std::string("ERROR");
    }
    return std::nullopt;
}

std::optional<std::string> NetworkState::SetVoiceRegistration(const RegistrationState state) {
    voice_state_ = state;
    if (voice_mode_ == 0U) {
        return std::nullopt;
    }
    const int stat = static_cast<int>(voice_state_);
    if (voice_mode_ == 2U) {
        return absl::StrFormat("+CREG: %d, \"%04x\", \"%04x\"\r", stat, area_code_, cell_id_);
    }
    return absl::StrFormat("+CREG: %d\r", stat);
}

std::optional<std::string> NetworkState::SetDataRegistration(const RegistrationState state,
                                                             const bool phys_channel_cfg_enabled) {
    data_state_ = state;
    if (data_mode_ == 0U) {
        return std::nullopt;
    }
    const int stat = static_cast<int>(data_state_);
    if (data_mode_ == 2U) {
        const int net = static_cast<int>(EffectiveDataNetwork(phys_channel_cfg_enabled));
        return absl::StrFormat("+CGREG: %u,%d,\"%04x\",\"%04x\",\"%04x\"\r", data_mode_, stat,
                               area_code_, cell_id_, net);
    }
    return absl::StrFormat("+CGREG: %u,%d\r", data_mode_, stat);
}

void NetworkState::SetSignalQuality(const SignalQuality quality) {
    signal_quality_ = quality;
    use_signal_profile_ = true;
}

void NetworkState::SetRawSignalStrength(const int rssi, const int ber) {
    raw_rssi_ = (rssi < 0 || rssi > static_cast<int>(kMaxGsmRssi)) ? kUnknownSignalValue
                                                                   : static_cast<uint8_t>(rssi);
    raw_ber_ = (ber < 0 || ber > static_cast<int>(kMaxGsmBer)) ? kUnknownSignalValue
                                                               : static_cast<uint8_t>(ber);
    use_signal_profile_ = false;
}

DataNetworkType NetworkState::EffectiveDataNetwork(const bool phys_channel_cfg_enabled) const {
    if (data_network_ == DataNetworkType::kNr && !phys_channel_cfg_enabled) {
        return DataNetworkType::kLte;
    }
    return data_network_;
}

const NetworkState::OperatorInfo* NetworkState::ActiveOperator(const bool radio_on) const {
    if (!radio_on) {
        return nullptr;
    }
    if (voice_state_ == RegistrationState::kHome) {
        return &operators_[0];
    }
    if (voice_state_ == RegistrationState::kRoaming) {
        return &operators_[1];
    }
    return nullptr;
}

}  // namespace goldfish::legacy
