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

#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "absl/strings/ascii.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_format.h"
#include "absl/strings/str_split.h"

#include "at_parse_utils.h"
#include "goldfish/parsing/from_chars.h"

namespace goldfish::legacy {
namespace {

using parsing::FromChars;

constexpr std::string_view kDefaultCellularAddress = "10.0.2.15/24";
constexpr std::string_view kLegacyWifiAddress = "192.168.200.2/24";

// 3GPP TS 23.003 section 9.1 limits an APN to 100 octets. The cap also bounds
// what AT+CGDCONT? echoes back for the four contexts.
constexpr size_t kMaxApnBytes = 100U;

// %CGFPCCFG downlink cell bandwidths (kHz) and Android ServiceState frequency ranges
// (4 = FREQUENCY_RANGE_MMWAVE for 5G NR, 0 = FREQUENCY_RANGE_UNKNOWN otherwise).
constexpr int kNrDownlinkBandwidthKhz = 50000;
constexpr int kDefaultDownlinkBandwidthKhz = 5000;
constexpr int kNrFrequencyRange = 4;
constexpr int kDefaultFrequencyRange = 0;

std::optional<PdpType> ParsePdpType(const std::string_view type) {
    if (type == "IP") {
        return PdpType::kIp;
    }
    if (type == "IPV6") {
        return PdpType::kIpv6;
    }
    if (type == "IPV4V6") {
        return PdpType::kIpv4v6;
    }
    if (type == "PPP") {
        return PdpType::kPpp;
    }
    return std::nullopt;
}

constexpr std::string_view FormatPdpType(const PdpType type) {
    switch (type) {
    case PdpType::kIp:
        return "IP";
    case PdpType::kIpv6:
        return "IPV6";
    case PdpType::kIpv4v6:
        return "IPV4V6";
    case PdpType::kPpp:
        return "PPP";
    }
    return "";
}

}  // namespace

DataContexts::DataContexts(const bool legacy_wifi) : legacy_wifi_(legacy_wifi) {}

std::string DataContexts::HandleDefineContext(const std::string_view args) {
    if (args == "=?") {
        return "+CGDCONT: (1-1),\"IP\",,,(0-2),(0-4)\rOK";
    }
    if (args == "?") {
        std::string out;
        for (size_t i = 0U; i < contexts_.size(); ++i) {
            const std::optional<Context>& ctx = contexts_[i];
            if (!ctx.has_value() || !ctx->active) {
                continue;
            }
            absl::StrAppendFormat(&out, "+CGDCONT: %zu,\"%s\",\"%s\",\"%s\",0,0\r", i + 1U,
                                  FormatPdpType(ctx->type), ctx->apn, AddressForType(ctx->type));
        }
        absl::StrAppend(&out, "OK");
        return out;
    }
    if (!absl::StartsWith(args, "=")) {
        return "ERROR: BAD COMMAND";
    }

    const std::vector<std::string_view> parts = absl::StrSplit(args.substr(1U), ',');
    if (parts.empty()) {
        return "ERROR: BAD COMMAND";
    }
    const std::optional<int> cid = FromChars<int>(absl::StripAsciiWhitespace(parts[0]));
    if (!cid.has_value() || *cid < 1 || *cid > static_cast<int>(kMaxDataContexts)) {
        return "ERROR: BAD COMMAND";
    }
    const size_t idx = static_cast<size_t>(*cid - 1);

    // TS 27.007 section 10.1.1: AT+CGDCONT=<cid> alone undefines the context.
    if (parts.size() == 1U) {
        contexts_[idx].reset();
        return "OK";
    }
    if (parts.size() < 3U) {
        return "ERROR: BAD COMMAND";
    }

    const std::optional<PdpType> pdp_type = ParsePdpType(StripQuotes(parts[1]));
    if (!pdp_type.has_value()) {
        return "ERROR: BAD COMMAND";
    }
    const std::string_view apn = StripQuotes(parts[2]);
    if (apn.size() > kMaxApnBytes || apn.find_first_of("\"\r\n") != std::string_view::npos) {
        return "ERROR: BAD COMMAND";
    }

    contexts_[idx] = Context{
        .type = *pdp_type,
        .apn = std::string(apn),
        .active = true,
    };
    return "OK";
}

std::string DataContexts::HandleActivateContext(const std::string_view args) {
    if (args == "?") {
        std::string out;
        for (size_t i = 0U; i < contexts_.size(); ++i) {
            if (!contexts_[i].has_value() || !contexts_[i]->active) {
                continue;
            }
            absl::StrAppendFormat(&out, "+CGACT: %zu,1\r", i + 1U);
        }
        absl::StrAppend(&out, "OK");
        return out;
    }
    // Legacy reference-ril sends AT+CGACT=1,0 in requestSetupDataCall() as a
    // connectivity no-op (matching QEMU-now modem.c); handle explicitly so CID 0
    // is never aliased to all contexts.
    if (args == "=1,0") {
        return "OK";
    }
    if (!absl::StartsWith(args, "=")) {
        return "ERROR: BAD COMMAND";
    }

    const std::vector<std::string_view> parts = absl::StrSplit(args.substr(1U), ',');
    if (parts.empty() || parts.size() > 2U) {
        return "ERROR: BAD COMMAND";
    }
    const std::optional<int> state = FromChars<int>(absl::StripAsciiWhitespace(parts[0]));
    if (!state.has_value() || (*state != 0 && *state != 1)) {
        return "ERROR: BAD COMMAND";
    }

    std::optional<size_t> target_idx;
    if (parts.size() == 2U) {
        const std::optional<int> parsed_cid = FromChars<int>(absl::StripAsciiWhitespace(parts[1]));
        if (!parsed_cid.has_value() || *parsed_cid < 1 ||
            *parsed_cid > static_cast<int>(kMaxDataContexts)) {
            return "ERROR: BAD COMMAND";
        }
        target_idx = static_cast<size_t>(*parsed_cid - 1);
    }

    SetContextActive(target_idx, *state == 1);
    return "OK";
}

void DataContexts::SetContextActive(const std::optional<size_t> index, const bool activate) {
    auto update = [activate](std::optional<Context>& ctx) {
        if (ctx.has_value()) {
            ctx->active = activate;
        }
    };
    if (index.has_value()) {
        update(contexts_[*index]);
        return;
    }
    for (std::optional<Context>& ctx : contexts_) {
        update(ctx);
    }
}

std::string DataContexts::HandleDataDial(const std::string_view dial_args,
                                         bool* const activated) const {
    std::optional<bool> context_active;
    if (dial_args == "*99#") {
        // No context is named, so any active context counts.
        context_active = std::any_of(contexts_.begin(), contexts_.end(),
                                     [](const std::optional<Context>& context) {
                                         return context.has_value() && context->active;
                                     });
    } else if (absl::StartsWith(dial_args, "*99***") && absl::EndsWith(dial_args, "#")) {
        const std::string_view cid_str = dial_args.substr(6U, dial_args.size() - 7U);
        const std::optional<int> cid = FromChars<int>(cid_str);
        if (cid.has_value() && *cid >= 1 && *cid <= static_cast<int>(kMaxDataContexts)) {
            const std::optional<Context>& context = contexts_[static_cast<size_t>(*cid - 1)];
            context_active = context.has_value() && context->active;
        }
    }
    if (!context_active.has_value()) {
        return "ERROR: BAD COMMAND";
    }
    if (activated != nullptr) {
        *activated = *context_active;
    }
    // The guest RIL dials whatever AT+CGDCONT= answered, and QEMU-now accepts the dial
    // unconditionally, so the answer does not depend on the context.
    return "OK";
}

std::string DataContexts::FormatPhysicalChannelConfigs(const DataNetworkType effective_rat) const {
    const bool is_nr = (effective_rat == DataNetworkType::kNr);
    const int bandwidth_khz = is_nr ? kNrDownlinkBandwidthKhz : kDefaultDownlinkBandwidthKhz;
    const int freq_range = is_nr ? kNrFrequencyRange : kDefaultFrequencyRange;
    const int rat_code = static_cast<int>(effective_rat);

    std::string out;
    for (size_t i = 0U; i < contexts_.size(); ++i) {
        if (!contexts_[i].has_value() || !contexts_[i]->active) {
            continue;
        }
        const size_t cid = i + 1U;
        // 1 = PRIMARY_SERVING, 2 = SECONDARY_SERVING (RIL_CellConnectionStatus).
        absl::StrAppendFormat(&out, "%%CGFPCCFG: 1,%d,%d,%d,%zu\r%%CGFPCCFG: 2,%d,%d,%d,%zu\r",
                              bandwidth_khz, rat_code, freq_range, cid, bandwidth_khz, rat_code,
                              freq_range, cid);
    }
    return out;
}

std::string_view DataContexts::AddressForType(const PdpType type) const {
    if (type == PdpType::kPpp) {
        return "";
    }
    return legacy_wifi_ ? kLegacyWifiAddress : kDefaultCellularAddress;
}

}  // namespace goldfish::legacy
