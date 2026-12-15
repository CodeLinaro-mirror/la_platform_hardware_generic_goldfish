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

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "absl/strings/ascii.h"
#include "absl/strings/escaping.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_format.h"
#include "absl/strings/str_split.h"

#include "goldfish/parsing/from_chars.h"
#include "goldfish/parsing/hexbin.h"

namespace goldfish::legacy {
namespace {

using parsing::BinToHex;
using parsing::FromChars;
using parsing::HexToBin;

constexpr std::string_view kDefaultImsi = "310260000000000";
constexpr std::string_view kDefaultVoicemailNumber = "15552175049";
constexpr std::string_view kAraMAid = "A00000015141434C00";

// 3GPP TS 51.011 SIM command codes for AT+CRSM.
constexpr int kCrsmReadBinary = 176;
constexpr int kCrsmReadRecord = 178;
constexpr int kCrsmGetResponse = 192;
constexpr int kCrsmUpdateBinary = 214;
constexpr int kCrsmUpdateRecord = 220;
constexpr int kCrsmStatus = 242;

// 3GPP TS 51.011 and CPHS 4.2 elementary file identifiers.
constexpr uint16_t kEfIccid = 0x2FE2U;
constexpr uint16_t kEfVmiCphs = 0x6F11U;
constexpr uint16_t kEfCffCphs = 0x6F13U;
constexpr uint16_t kEfSpnCphs = 0x6F14U;
constexpr uint16_t kEfInfoCphs = 0x6F16U;
constexpr uint16_t kEfSst = 0x6F38U;
constexpr uint16_t kEfMsisdn = 0x6F40U;
constexpr uint16_t kEfSpn = 0x6F46U;
constexpr uint16_t kEfFplmn = 0x6F7BU;
constexpr uint16_t kEfAd = 0x6FADU;
constexpr uint16_t kEfPnn = 0x6FC5U;
constexpr uint16_t kEfMbdn = 0x6FC7U;
constexpr uint16_t kEfMbi = 0x6FC9U;
constexpr uint16_t kEfMwis = 0x6FCAU;
constexpr uint16_t kEfSpdi = 0x6FCDU;

// ISO 7816-4 instruction bytes for AT+CGLA.
constexpr uint8_t kInsManageChannel = 0x70U;
constexpr uint8_t kInsSelect = 0xA4U;
constexpr uint8_t kInsReadBinary = 0xB0U;
constexpr uint8_t kInsGetData = 0xCAU;
constexpr uint8_t kInsStatus = 0xF2U;

// ETSI TS 102 221 / ISO 7816-4 instruction classes (upper nibble of CLA).
constexpr uint8_t kApduClaGetResponse = 0x00U;
constexpr uint8_t kApduClaManageChannel = 0x00U;
constexpr uint8_t kApduClaReadBinary = 0x00U;
constexpr uint8_t kApduClaSelect = 0x00U;
constexpr uint8_t kApduClaStatus = 0x80U;

constexpr uint8_t kFileTypeEf = 0x04U;
constexpr uint8_t kStructureTransparent = 0x00U;
constexpr uint8_t kStructureLinearFixed = 0x01U;

// Static EF payloads per 3GPP TS 51.011 and CPHS 4.2.
constexpr std::array<uint8_t, 10U> kIccidBytes = {
    0x98U, 0x10U, 0x14U, 0x30U, 0x12U, 0x11U, 0x81U, 0x15U, 0x70U, 0x02U,
};
constexpr std::array<uint8_t, 4U> kAdBytes = {0x00U, 0x00U, 0x00U, 0x03U};
constexpr std::array<uint8_t, 4U> kMbiRecord = {0x01U, 0x00U, 0x00U, 0x00U};
constexpr std::array<uint8_t, 5U> kMwisRecord = {0x00U, 0x00U, 0x00U, 0x00U, 0x00U};
constexpr std::array<uint8_t, 1U> kCphsInactiveFlag = {0x55U};
constexpr std::array<uint8_t, 2U> kInfoCphsBytes = {0x02U, 0x33U};
constexpr std::array<uint8_t, 15U> kSstBytes = {
    0xFFU, 0x30U, 0xFFU, 0xFFU, 0x3CU, 0x00U, 0x3CU, 0x03U,
    0x00U, 0x0CU, 0x00U, 0x00U, 0xF0U, 0x3FU, 0x00U,
};
// Default CTS carrier API certificate SHA-1 hash for ARA-M GET DATA (FF40).
constexpr std::array<uint8_t, 20U> kCtsCarrierApiCertSha1 = {
    0x61U, 0xEDU, 0x37U, 0x7EU, 0x85U, 0xD3U, 0x86U, 0xA8U, 0xDFU, 0xEEU,
    0x6BU, 0x86U, 0x4BU, 0xD8U, 0x5BU, 0x0BU, 0xFAU, 0xA5U, 0xAFU, 0x81U,
};
constexpr std::string_view kCtsCarrierApiPackage = "android.carrierapi.cts";

struct EfDescriptor {
    uint16_t file_id;
    uint16_t file_size;
    uint8_t access_byte;
    uint8_t structure;
    uint8_t record_length;
};

constexpr std::array<EfDescriptor, 13U> kEfTable = {{
    {kEfIccid, 10U, 0x0FU, kStructureTransparent, 0U},
    {kEfAd, 4U, 0x0AU, kStructureTransparent, 0U},
    {kEfMsisdn, 128U, 0x11U, kStructureLinearFixed, 32U},
    {kEfMbi, 8U, 0x11U, kStructureLinearFixed, 4U},
    {kEfMbdn, 64U, 0x11U, kStructureLinearFixed, 32U},
    {kEfMwis, 10U, 0x11U, kStructureLinearFixed, 5U},
    {kEfVmiCphs, 1U, 0x11U, kStructureTransparent, 0U},
    {kEfCffCphs, 1U, 0x11U, kStructureTransparent, 0U},
    {kEfSpnCphs, 20U, 0x1AU, kStructureTransparent, 0U},
    {kEfPnn, 240U, 0x0AU, kStructureLinearFixed, 24U},
    {kEfSst, 15U, 0x1AU, kStructureTransparent, 0U},
    {kEfInfoCphs, 2U, 0x1AU, kStructureTransparent, 0U},
    {kEfFplmn, 15U, 0x11U, kStructureTransparent, 0U},
}};

const EfDescriptor* FindEf(const int file_id) {
    if (file_id < 0 || file_id > 0xFFFF) {
        return nullptr;
    }
    const uint16_t fid = static_cast<uint16_t>(file_id);
    for (const EfDescriptor& ef : kEfTable) {
        if (ef.file_id == fid) {
            return &ef;
        }
    }
    return nullptr;
}

// Builds a 15-byte GSM 11.11 / 3GPP TS 51.011 section 9.2.1 GET RESPONSE header.
std::string BuildGsm1111HeaderHex(const EfDescriptor& ef) {
    const std::array<uint8_t, 15U> hdr = {
        0x00U,
        0x00U,
        static_cast<uint8_t>((ef.file_size >> 8U) & 0xFFU),
        static_cast<uint8_t>(ef.file_size & 0xFFU),
        static_cast<uint8_t>((ef.file_id >> 8U) & 0xFFU),
        static_cast<uint8_t>(ef.file_id & 0xFFU),
        kFileTypeEf,
        0x00U,
        ef.access_byte,
        0xA0U,
        0xAAU,
        0x01U,  // File status: not invalidated.
        0x02U,  // Length of following data.
        ef.structure,
        ef.record_length,
    };
    return BinToHex(hdr);
}

// Encodes a 32-byte EF_MSISDN / EF_MBDN record per 3GPP TS 51.011 section 10.5.1.
std::array<uint8_t, 32U> EncodeDiallingRecord(const std::string_view alpha_tag,
                                              const std::string_view digits) {
    std::array<uint8_t, 32U> rec;
    rec.fill(0xFFU);

    constexpr size_t kAlphaBytes = 18U;
    const size_t copy_len = std::min(alpha_tag.size(), kAlphaBytes);
    for (size_t i = 0U; i < copy_len; ++i) {
        rec[i] = static_cast<uint8_t>(alpha_tag[i]);
    }

    // Footer starts at byte 18: [bcd_len][ton_npi][10 BCD bytes][ccp=FF][ext1=FF].
    const size_t max_digits = 20U;
    const size_t count = std::min(digits.size(), max_digits);
    const size_t bcd_bytes = (count + 1U) / 2U;
    rec[kAlphaBytes] = static_cast<uint8_t>(1U + bcd_bytes);
    rec[kAlphaBytes + 1U] = 0x91U;  // International TON + ISDN/telephony NPI.

    for (size_t i = 0U; i < bcd_bytes; ++i) {
        const uint8_t low = static_cast<uint8_t>(digits[2U * i] - '0') & 0x0FU;
        const uint8_t high = (2U * i + 1U < count)
                                     ? static_cast<uint8_t>(digits[2U * i + 1U] - '0') & 0x0FU
                                     : 0x0FU;
        rec[kAlphaBytes + 2U + i] = static_cast<uint8_t>((high << 4U) | low);
    }
    return rec;
}

std::array<uint8_t, 20U> BuildSpnCphsBytes() {
    std::array<uint8_t, 20U> out;
    out.fill(0xFFU);
    constexpr std::string_view kName = "Android";
    for (size_t i = 0U; i < kName.size(); ++i) {
        out[i] = static_cast<uint8_t>(kName[i]);
    }
    return out;
}

// Encodes a 24-byte EF_PNN record per 3GPP TS 51.011 section 10.3.41.
std::array<uint8_t, 24U> BuildPnnRecord() {
    std::array<uint8_t, 24U> out;
    out.fill(0xFFU);

    // Pack ASCII "Android" (all basic GSM 7-bit characters) into 7-bit septets.
    constexpr std::string_view kName = "Android";
    std::vector<uint8_t> packed;
    uint32_t bit_buf = 0U;
    unsigned int bit_count = 0U;
    for (const char ch : kName) {
        bit_buf |= (static_cast<uint32_t>(ch) & 0x7FU) << bit_count;
        bit_count += 7U;
        while (bit_count >= 8U) {
            packed.push_back(static_cast<uint8_t>(bit_buf & 0xFFU));
            bit_buf >>= 8U;
            bit_count -= 8U;
        }
    }
    uint8_t spare_bits = 0U;
    if (bit_count > 0U) {
        packed.push_back(static_cast<uint8_t>(bit_buf & 0xFFU));
        spare_bits = static_cast<uint8_t>(8U - bit_count);
    }

    // TLV: tag 0x43 (Full Name), len = 1 + packed.size(), coding = 0x80 | spare_bits.
    out[0] = 0x43U;
    out[1] = static_cast<uint8_t>(1U + packed.size());
    out[2] = static_cast<uint8_t>(0x80U | (spare_bits & 0x07U));
    for (size_t i = 0U; i < packed.size() && (3U + i) < out.size(); ++i) {
        out[3U + i] = packed[i];
    }
    return out;
}

std::vector<uint8_t> EncodeTlv(const uint16_t tag, const std::span<const uint8_t> value) {
    std::vector<uint8_t> out;
    if (tag > 0xFFU) {
        out.push_back(static_cast<uint8_t>((tag >> 8U) & 0xFFU));
    }
    out.push_back(static_cast<uint8_t>(tag & 0xFFU));
    // Short-form BER-TLV length suffices for payloads < 128 bytes.
    out.push_back(static_cast<uint8_t>(value.size()));
    out.insert(out.end(), value.begin(), value.end());
    return out;
}

// Builds the GlobalPlatform SEAC v1.1 ALL_REF_AR_DO (FF40) response with the
// default CTS carrier API rule.
std::string BuildDefaultAraMRulesHex() {
    const std::vector<uint8_t> cert_do = EncodeTlv(0xC1U, kCtsCarrierApiCertSha1);
    const std::vector<uint8_t> pkg_bytes(kCtsCarrierApiPackage.begin(),
                                         kCtsCarrierApiPackage.end());
    const std::vector<uint8_t> pkg_do = EncodeTlv(0xCAU, pkg_bytes);

    std::vector<uint8_t> ref_payload;
    ref_payload.insert(ref_payload.end(), cert_do.begin(), cert_do.end());
    ref_payload.insert(ref_payload.end(), pkg_do.begin(), pkg_do.end());
    const std::vector<uint8_t> ref_do = EncodeTlv(0xE1U, ref_payload);

    const std::array<uint8_t, 8U> full_perm = {0U, 0U, 0U, 0U, 0U, 0U, 0U, 0U};
    const std::vector<uint8_t> perm_do = EncodeTlv(0xDBU, full_perm);
    const std::vector<uint8_t> ar_do = EncodeTlv(0xE3U, perm_do);

    std::vector<uint8_t> ref_ar_payload;
    ref_ar_payload.insert(ref_ar_payload.end(), ref_do.begin(), ref_do.end());
    ref_ar_payload.insert(ref_ar_payload.end(), ar_do.begin(), ar_do.end());
    const std::vector<uint8_t> ref_ar_do = EncodeTlv(0xE2U, ref_ar_payload);
    const std::vector<uint8_t> all_do = EncodeTlv(0xFF40U, ref_ar_do);

    return absl::AsciiStrToUpper(BinToHex(all_do));
}

bool IsValidPinDigits(const std::string_view pin) {
    if (pin.size() < 4U || pin.size() > 8U) {
        return false;
    }
    return std::all_of(pin.begin(), pin.end(),
                       [](const char ch) { return std::isdigit(static_cast<unsigned char>(ch)); });
}

std::string FormatFcpForFileId(const uint16_t fid) {
    const std::array<uint8_t, 6U> fcp = {
        0x62U,
        0x04U,
        0x83U,
        0x02U,
        static_cast<uint8_t>((fid >> 8U) & 0xFFU),
        static_cast<uint8_t>(fid & 0xFFU),
    };
    return BinToHex(fcp);
}

// Formats a `+CGLA: <sw1>,<sw2>,<payload>\rOK` reply, substituting `""` when
// `payload_hex` is empty. API 26-29 guest RILs (`requestSimTransmitApduChannel`)
// omit `memset` on `RIL_SIM_IO_Response` and only populate `simResponse` when
// `at_tok_hasmore()` is non-zero; a bare trailing comma leaves `**p_cur == '\0'`,
// whereas `""` parses via `at_tok_nextstr()` to `""`, which `libril.so`
// (`convertCharPtrToHidlString`) converts to the same empty `hidl_string` as
// `nullptr`.
std::string FormatCglaResponse(const uint8_t sw1, const uint8_t sw2,
                               const std::string_view payload_hex) {
    const std::string_view field = payload_hex.empty() ? "\"\"" : payload_hex;
    return absl::StrCat("+CGLA: ", static_cast<unsigned int>(sw1), ",",
                        static_cast<unsigned int>(sw2), ",", field, "\rOK");
}

}  // namespace

SimCard::SimCard(const bool present, const int base_port)
        : status_(present ? SimStatus::kReady : SimStatus::kAbsent) {
    channels_[0].open = true;
    channels_[0].selected_fid = kMasterFileId;
    const int port_suffix = static_cast<int>(std::abs(static_cast<int64_t>(base_port)) % 10000);
    const std::string msisdn_digits = absl::StrFormat("1555521%04d", port_suffix);
    msisdn_record_ = EncodeDiallingRecord("", msisdn_digits);
    mbdn_record_ = EncodeDiallingRecord("Voicemail", kDefaultVoicemailNumber);
    fplmn_bytes_.fill(0xFFU);
}

void SimCard::SetStatus(const SimStatus status) {
    status_ = status;
    if (status == SimStatus::kReady) {
        pin_retries_ = 3;
        puk_retries_ = 6;
    }
}

std::string SimCard::HandlePinQuery() const {
    switch (status_) {
    case SimStatus::kAbsent:
        return "+CPIN: ABSENT\rOK";
    case SimStatus::kNotReady:
        return "+CME ERROR: 14";
    case SimStatus::kReady:
        if (carrier_restricted_) {
            return "+CPIN: RESTRICTED\rOK";
        }
        return "+CPIN: READY\rOK";
    case SimStatus::kPin:
        return "+CPIN: SIM PIN\rOK";
    case SimStatus::kPuk:
        return "+CPIN: SIM PUK\rOK";
    case SimStatus::kNetworkPersonalization:
        return "+CPIN: PH-NET PIN\rOK";
    }
    return "+CPIN: ABSENT\rOK";
}

std::string SimCard::HandlePinCommand(const std::string_view args) {
    switch (status_) {
    case SimStatus::kAbsent:
    case SimStatus::kNotReady:
        return "+CME ERROR: 10";

    case SimStatus::kPin:
        if (!IsValidPinDigits(args)) {
            return "+CME ERROR: BAD FORMAT";
        }
        if (args == pin_) {
            status_ = SimStatus::kReady;
            pin_retries_ = 3;
            return "+CPIN: READY\rOK";
        }
        --pin_retries_;
        if (pin_retries_ <= 0) {
            status_ = SimStatus::kPuk;
            return "+CME ERROR: 12";
        }
        return "+CME ERROR: 16";

    case SimStatus::kPuk: {
        const std::vector<std::string_view> parts = absl::StrSplit(args, ',');
        if (parts.size() != 2U || !IsValidPinDigits(parts[0]) || !IsValidPinDigits(parts[1])) {
            return "+CME ERROR: BAD FORMAT";
        }
        if (parts[0] == puk_) {
            pin_ = std::string(parts[1]);
            status_ = SimStatus::kReady;
            pin_retries_ = 3;
            puk_retries_ = 6;
            return "+CPIN: READY\rOK";
        }
        --puk_retries_;
        if (puk_retries_ <= 0) {
            status_ = SimStatus::kAbsent;
            return "+CME ERROR: 10";
        }
        return "+CME ERROR: 16";
    }

    case SimStatus::kReady: {
        const std::vector<std::string_view> parts = absl::StrSplit(args, ',');
        if (parts.size() != 2U || !IsValidPinDigits(parts[0]) || !IsValidPinDigits(parts[1])) {
            return "+CME ERROR: BAD FORMAT";
        }
        if (parts[0] != pin_) {
            return "+CME ERROR: BAD FORMAT";
        }
        pin_ = std::string(parts[1]);
        return "+CPIN: READY\rOK";
    }

    case SimStatus::kNetworkPersonalization:
        return "+CME ERROR: BAD FORMAT";
    }

    return "+CME ERROR: BAD FORMAT";
}

std::string SimCard::HandleImsi(bool* const succeeded) const {
    if (status_ == SimStatus::kAbsent) {
        if (succeeded != nullptr) {
            *succeeded = false;
        }
        return "+CME ERROR: 10";
    }
    if (succeeded != nullptr) {
        *succeeded = true;
    }
    return absl::StrCat(kDefaultImsi, "\rOK");
}

std::string SimCard::HandleCrsm(const std::string_view args) {
    if (status_ == SimStatus::kAbsent) {
        return "+CME ERROR: 10";
    }

    const std::vector<std::string_view> parts = absl::StrSplit(args, ',');
    if (parts.size() < 5U) {
        return "ERROR: BAD COMMAND";
    }

    const std::optional<int> cmd = FromChars<int>(parts[0]);
    const std::optional<int> fid = FromChars<int>(parts[1]);
    const std::optional<int> p1 = FromChars<int>(parts[2]);
    const std::optional<int> p2 = FromChars<int>(parts[3]);
    const std::optional<int> p3 = FromChars<int>(parts[4]);
    if (!cmd.has_value() || !fid.has_value() || !p1.has_value() || !p2.has_value() ||
        !p3.has_value()) {
        return "ERROR: BAD COMMAND";
    }

    const std::string_view data_hex = parts.size() >= 6U ? parts[5] : std::string_view();
    switch (*cmd) {
    case kCrsmGetResponse:
        return HandleGetResponse(*fid, *p1, *p2, *p3);
    case kCrsmReadBinary:
        return HandleReadBinary(*fid, *p1, *p2, *p3);
    case kCrsmReadRecord:
        return HandleReadRecord(*fid, *p1, *p2, *p3);
    case kCrsmUpdateBinary:
        return HandleUpdateBinary(*fid, *p1, *p2, *p3, data_hex);
    case kCrsmUpdateRecord:
        return HandleUpdateRecord(*fid, *p1, *p2, *p3, data_hex);
    case kCrsmStatus:
        return HandleStatus(*fid, *p1, *p2, *p3);
    default:
        return "ERROR: BAD COMMAND";
    }
}

std::string SimCard::HandleGetResponse(const int file_id, const int p1, const int p2,
                                       const int p3) const {
    if (p1 != 0 || p2 != 0 || p3 != 15) {
        return "ERROR: BAD COMMAND";
    }
    if (file_id == static_cast<int>(kEfSpn) || file_id == static_cast<int>(kEfSpdi)) {
        return "+CRSM: 148,4\rOK";
    }
    const EfDescriptor* const ef = FindEf(file_id);
    if (ef == nullptr) {
        return "ERROR: BAD COMMAND";
    }
    return absl::StrCat("+CRSM: 144,0,", BuildGsm1111HeaderHex(*ef), "\rOK");
}

std::string SimCard::HandleReadBinary(const int file_id, const int p1, const int p2,
                                      const int p3) const {
    if (p1 < 0 || p1 > 0xFF || p2 < 0 || p2 > 0xFF || p3 <= 0) {
        return "ERROR: BAD COMMAND";
    }
    const size_t offset = (static_cast<size_t>(p1) << 8U) | static_cast<size_t>(p2);
    const size_t length = static_cast<size_t>(p3);

    static const std::array<uint8_t, 20U> kSpnCphsBytes = BuildSpnCphsBytes();
    std::span<const uint8_t> content;
    switch (file_id) {
    case kEfIccid:
        content = kIccidBytes;
        break;
    case kEfAd:
        content = kAdBytes;
        break;
    case kEfVmiCphs:
    case kEfCffCphs:
        content = kCphsInactiveFlag;
        break;
    case kEfSpnCphs:
        content = kSpnCphsBytes;
        break;
    case kEfSst:
        content = kSstBytes;
        break;
    case kEfInfoCphs:
        content = kInfoCphsBytes;
        break;
    case kEfFplmn:
        content = fplmn_bytes_;
        break;
    default:
        return "ERROR: BAD COMMAND";
    }

    if (offset > content.size() || length > content.size() - offset) {
        return "ERROR: BAD COMMAND";
    }
    return absl::StrCat("+CRSM: 144,0,", BinToHex(content.subspan(offset, length)), "\rOK");
}

std::string SimCard::HandleReadRecord(const int file_id, const int p1, const int p2,
                                      const int p3) const {
    if (p1 != 1 || p2 != 4 || p3 <= 0) {
        return "ERROR: BAD COMMAND";
    }
    const size_t length = static_cast<size_t>(p3);

    static const std::array<uint8_t, 24U> kPnnRecord = BuildPnnRecord();
    std::span<const uint8_t> record;
    switch (file_id) {
    case kEfMsisdn:
        record = msisdn_record_;
        break;
    case kEfMbi:
        record = kMbiRecord;
        break;
    case kEfMbdn:
        record = mbdn_record_;
        break;
    case kEfMwis:
        record = kMwisRecord;
        break;
    case kEfPnn:
        record = kPnnRecord;
        break;
    default:
        return "ERROR: BAD COMMAND";
    }

    if (length != record.size()) {
        return "ERROR: BAD COMMAND";
    }
    return absl::StrCat("+CRSM: 144,0,", BinToHex(record), "\rOK");
}

std::string SimCard::HandleUpdateBinary(const int file_id, const int p1, const int p2, const int p3,
                                        const std::string_view data_hex) {
    if (file_id != static_cast<int>(kEfFplmn) || p1 < 0 || p1 > 0xFF || p2 < 0 || p2 > 0xFF ||
        p3 <= 0) {
        return "ERROR: BAD COMMAND";
    }
    const size_t offset = (static_cast<size_t>(p1) << 8U) | static_cast<size_t>(p2);
    const size_t length = static_cast<size_t>(p3);
    if (offset > fplmn_bytes_.size() || length > fplmn_bytes_.size() - offset) {
        return "ERROR: BAD COMMAND";
    }
    const std::optional<std::vector<uint8_t>> bytes = HexToBin(data_hex);
    if (!bytes.has_value() || bytes->size() != length) {
        return "ERROR: BAD COMMAND";
    }
    std::copy(bytes->begin(), bytes->end(),
              fplmn_bytes_.begin() + static_cast<std::ptrdiff_t>(offset));
    return "+CRSM: 144,0\rOK";
}

std::string SimCard::HandleUpdateRecord(const int file_id, const int p1, const int p2, const int p3,
                                        const std::string_view data_hex) {
    if (file_id != static_cast<int>(kEfMbdn) || p1 != 1 || p2 != 4 ||
        p3 != static_cast<int>(mbdn_record_.size())) {
        return "ERROR: BAD COMMAND";
    }
    const std::optional<std::vector<uint8_t>> bytes = HexToBin(data_hex);
    if (!bytes.has_value() || bytes->size() != mbdn_record_.size()) {
        return "ERROR: BAD COMMAND";
    }
    std::copy(bytes->begin(), bytes->end(), mbdn_record_.begin());
    return "+CRSM: 144,0\rOK";
}

std::string SimCard::HandleStatus(const int file_id, const int p1, const int p2,
                                  const int p3) const {
    if (file_id != 0 || p1 != 0 || p2 != 0 || p3 != 0) {
        return "ERROR: BAD COMMAND";
    }
    return absl::StrCat("+CRSM: 144,0,", last_status_fcp_hex_, "\rOK");
}

std::string SimCard::HandleCsim(const std::string_view args) const {
    if (status_ == SimStatus::kAbsent) {
        return "+CME ERROR: 10";
    }

    const size_t comma = args.find(',');
    if (comma == std::string_view::npos) {
        return "+CSIM:4, \"6D06\"\rOK";
    }
    const std::optional<size_t> declared_len =
            FromChars<size_t>(absl::StripAsciiWhitespace(args.substr(0U, comma)));
    std::string_view rest = absl::StripAsciiWhitespace(args.substr(comma + 1U));
    if (!declared_len.has_value() || rest.size() < 2U || rest.front() != '"' ||
        rest.back() != '"') {
        return "+CSIM:4, \"6D06\"\rOK";
    }
    const std::string_view payload = rest.substr(1U, rest.size() - 2U);
    if (*declared_len == 0U || payload.empty()) {
        return "+CSIM:4, \"6D06\"\rOK";
    }

    // Legacy Goldfish RIL formats GSM EAP-SIM authentication as:
    // "00880080<len_hex><challenge>00" (requiring at least 12 challenge bytes).
    constexpr std::string_view kGsmAuthPrefix = "00880080";
    if (!absl::StartsWithIgnoreCase(payload, kGsmAuthPrefix) || payload.size() < 24U) {
        return "+CSIM:4, \"6D06\"\rOK";
    }

    // Derive deterministic 4-byte SRES + 8-byte Kc from challenge bytes [10..21].
    std::string raw(14U, '\0');
    raw[0] = 0x04;
    for (size_t i = 0U; i < 4U; ++i) {
        raw[1U + i] = payload[10U + i];
    }
    raw[5] = 0x08;
    for (size_t i = 0U; i < 8U; ++i) {
        raw[6U + i] = payload[14U + i];
    }

    const std::string b64 = absl::Base64Escape(raw);
    const std::string response_str = absl::StrCat(b64, "0900");
    return absl::StrFormat("+CSIM:%zu, \"%s\"\rOK", response_str.size(), response_str);
}

std::string SimCard::HandleCarrierRestrictions(const std::string_view args) {
    const std::vector<std::string_view> parts = absl::StrSplit(args, ',');
    if (parts.size() != 2U) {
        return "ERROR: BAD COMMAND";
    }
    const std::optional<int> allowed = FromChars<int>(parts[0]);
    const std::optional<int> excluded = FromChars<int>(parts[1]);
    if (!allowed.has_value() || !excluded.has_value() || *allowed < 0 || *excluded < 0) {
        return "ERROR: BAD COMMAND";
    }
    carrier_restricted_ = (*allowed > 0 || *excluded > 0);
    return "+CRRSTR: OK\rOK";
}

std::string SimCard::HandleOpenLogicalChannel(const std::string_view args) {
    if (status_ == SimStatus::kAbsent) {
        return "+CME ERROR: 10";
    }
    const std::string_view trimmed = absl::StripAsciiWhitespace(args);
    if (trimmed.empty()) {
        return "+CME ERROR: 21";
    }
    for (size_t ch = 1U; ch < kMaxLogicalChannels; ++ch) {
        if (!channels_[ch].open) {
            channels_[ch].open = true;
            channels_[ch].aid = absl::AsciiStrToUpper(trimmed);
            channels_[ch].selected_fid = kMasterFileId;
            return absl::StrFormat("%zu\rOK", ch);
        }
    }
    return "+CME ERROR: 7";
}

std::string SimCard::HandleCloseLogicalChannel(const std::string_view args) {
    const std::optional<int> ch = FromChars<int>(absl::StripAsciiWhitespace(args));
    if (!ch.has_value() || *ch < 1 || *ch >= static_cast<int>(kMaxLogicalChannels)) {
        return "+CME ERROR: 21";
    }
    const size_t idx = static_cast<size_t>(*ch);
    if (!channels_[idx].open) {
        return "+CME ERROR: 21";
    }
    channels_[idx] = LogicalChannel{};
    return "+CCHC\rOK";
}

std::string SimCard::HandleTransmitLogicalChannel(const std::string_view args) {
    if (status_ == SimStatus::kAbsent) {
        return "+CME ERROR: 10";
    }

    const std::vector<std::string_view> parts = absl::StrSplit(args, ',');
    if (parts.size() != 3U) {
        return "+CME ERROR: 21";
    }
    const std::optional<int> ch = FromChars<int>(absl::StripAsciiWhitespace(parts[0]));
    const std::optional<size_t> declared_len =
            FromChars<size_t>(absl::StripAsciiWhitespace(parts[1]));
    const std::string_view apdu_hex = absl::StripAsciiWhitespace(parts[2]);
    if (!ch.has_value() || !declared_len.has_value() || *ch < 0 ||
        *ch >= static_cast<int>(kMaxLogicalChannels) || apdu_hex.size() != *declared_len) {
        return "+CME ERROR: 21";
    }
    const size_t idx = static_cast<size_t>(*ch);
    if (!channels_[idx].open) {
        return "+CME ERROR: 21";
    }

    const std::optional<std::vector<uint8_t>> apdu = HexToBin(apdu_hex);
    if (!apdu.has_value() || apdu->size() < 4U) {
        return "+CME ERROR: 21";
    }

    const uint8_t apdu_class = static_cast<uint8_t>((*apdu)[0] & 0xF0U);
    const uint8_t ins = (*apdu)[1];
    const uint8_t p1 = (*apdu)[2];
    const uint8_t p2 = (*apdu)[3];
    const uint8_t p3 = apdu->size() >= 5U ? (*apdu)[4] : 0U;

    switch (ins) {
    case kInsGetData:
        return HandleApduGetData(idx, apdu_class, p1, p2);
    case kInsSelect:
        return HandleApduSelect(idx, apdu_class, p1, p2, *apdu);
    case kInsReadBinary:
        return HandleApduReadBinary(idx, apdu_class, p1, p2, *apdu);
    case kInsStatus:
        return HandleApduStatus(idx, apdu_class, p1, p2, p3);
    case kInsManageChannel:
        return HandleApduManageChannel(apdu_class, p1, p2, p3);
    default:
        return FormatCglaResponse(0x6EU, 0x00U, "");  // 0x6E00: CLA/INS not supported.
    }
}

std::string SimCard::HandleApduGetData(const size_t channel, const uint8_t apdu_class,
                                       const uint8_t p1, const uint8_t p2) const {
    if (apdu_class != kApduClaStatus) {
        return FormatCglaResponse(0x6EU, 0x00U, "");  // 0x6E00: CLA not supported.
    }
    if (p1 != 0xFFU || p2 != 0x40U || channels_[channel].aid != kAraMAid) {
        return FormatCglaResponse(0x6AU, 0x86U, "");  // 0x6A86: Incorrect P1/P2.
    }
    static const std::string kDefaultRules = BuildDefaultAraMRulesHex();
    return FormatCglaResponse(0x90U, 0x00U, kDefaultRules);
}

std::string SimCard::HandleApduSelect(const size_t channel, const uint8_t apdu_class,
                                      const uint8_t p1, const uint8_t p2,
                                      const std::span<const uint8_t> apdu) {
    if (apdu_class != kApduClaSelect) {
        return FormatCglaResponse(0x6EU, 0x00U, "");  // 0x6E00: CLA not supported.
    }
    if (p1 != 0x00U || (p2 != 0x0CU && p2 != 0x04U) || apdu.size() < 7U || apdu[4] != 0x02U) {
        return FormatCglaResponse(0x6AU, 0x86U, "");  // 0x6A86: Incorrect P1/P2 or Lc.
    }
    const uint16_t fid = static_cast<uint16_t>((static_cast<uint16_t>(apdu[5]) << 8U) | apdu[6]);
    if (fid != kEfIccid && fid != kMasterFileId && fid != 0x2F06U) {
        return FormatCglaResponse(0x6AU, 0x82U, "");  // 0x6A82: File not found.
    }
    channels_[channel].selected_fid = fid;
    const std::string fcp = FormatFcpForFileId(fid);
    last_status_fcp_hex_ = fcp;
    if (p2 == 0x0CU) {
        return FormatCglaResponse(0x90U, 0x00U, "");
    }
    return FormatCglaResponse(0x90U, 0x00U, fcp);
}

std::string SimCard::HandleApduReadBinary(const size_t channel, const uint8_t apdu_class,
                                          const uint8_t p1, const uint8_t p2,
                                          const std::span<const uint8_t> apdu) const {
    if (apdu_class != kApduClaReadBinary) {
        return FormatCglaResponse(0x6EU, 0x00U, "");  // 0x6E00: CLA not supported.
    }
    if (channels_[channel].selected_fid != kEfIccid) {
        return FormatCglaResponse(0x6AU, 0x82U, "");  // 0x6A82: File not found.
    }
    const size_t offset = (static_cast<size_t>(p1) << 8U) | static_cast<size_t>(p2);
    const size_t le = (apdu.size() >= 5U && apdu[4] != 0U)
                              ? static_cast<size_t>(apdu[4])
                              : (kIccidBytes.size() - std::min(offset, kIccidBytes.size()));
    if (offset > kIccidBytes.size() || le > kIccidBytes.size() - offset) {
        return FormatCglaResponse(0x6AU, 0x86U, "");  // 0x6A86: Incorrect P1/P2.
    }
    return FormatCglaResponse(0x90U, 0x00U,
                              BinToHex(std::span<const uint8_t>(kIccidBytes).subspan(offset, le)));
}

std::string SimCard::HandleApduStatus(const size_t channel, const uint8_t apdu_class,
                                      const uint8_t p1, const uint8_t p2, const uint8_t p3) const {
    if (apdu_class != kApduClaStatus && apdu_class != kApduClaGetResponse) {
        return FormatCglaResponse(0x6EU, 0x00U, "");  // 0x6E00: CLA not supported.
    }
    if (apdu_class == kApduClaStatus && p1 == 0x00U && p2 == 0x00U && p3 == 0x00U) {
        const uint16_t fid = channels_[channel].selected_fid;
        if (fid == 0U) {
            return FormatCglaResponse(0x6AU, 0x82U, "");  // 0x6A82: File not found.
        }
        return FormatCglaResponse(0x90U, 0x00U, FormatFcpForFileId(fid));
    }
    return FormatCglaResponse(0x6AU, 0x86U, "");  // 0x6A86: Incorrect P1/P2.
}

std::string SimCard::HandleApduManageChannel(const uint8_t apdu_class, const uint8_t p1,
                                             const uint8_t p2, const uint8_t p3) {
    if (apdu_class != kApduClaManageChannel) {
        return FormatCglaResponse(0x6EU, 0x00U, "");  // 0x6E00: CLA not supported.
    }
    if (p1 == 0x00U && p2 == 0x00U && p3 == 0x00U) {
        for (size_t free_ch = 1U; free_ch < kMaxLogicalChannels; ++free_ch) {
            if (!channels_[free_ch].open) {
                channels_[free_ch].open = true;
                channels_[free_ch].selected_fid = kMasterFileId;
                return FormatCglaResponse(0x90U, 0x00U, absl::StrFormat("%02x", free_ch));
            }
        }
        return "+CME ERROR: 7";
    }
    if (p1 == 0x80U && p2 >= 1U && p2 < kMaxLogicalChannels && p3 == 0x00U && channels_[p2].open) {
        channels_[p2] = LogicalChannel{};
        return FormatCglaResponse(0x90U, 0x00U, "");
    }
    return "+CME ERROR: 21";
}

}  // namespace goldfish::legacy
