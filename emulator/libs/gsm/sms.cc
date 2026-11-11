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
#include "goldfish/gsm/sms.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <climits>
#include <cstring>
#include <optional>
#include <utility>
#include <vector>

#include "absl/base/optimization.h"
#include "absl/log/check.h"
#include "absl/strings/str_cat.h"
#include "absl/time/civil_time.h"
#include "absl/time/time.h"

#include "goldfish/gsm/alphabet.h"
#include "utf8proc.h"

namespace goldfish::gsm {
using parsing::Utf8Iterator;

namespace {

constexpr size_t kMaxSeptetsPerPdu = 160;
constexpr size_t kMaxBytesPerPdu = 140;
constexpr size_t kMaxMultipartPdus = 255;

/*
 * If a message does not fit onto one PDU, it is delivered
 * via several PDU but each one needs an extra header.
 */
constexpr size_t kMaxSeptetsWithHeaderPerPdu = 153;
constexpr size_t kMaxBytesWithHeaderPerPdu = 134;
constexpr size_t kMaxUtf16UnitsPerPdu = kMaxBytesPerPdu / sizeof(uint16_t);
constexpr size_t kMaxUtf16UnitsWithHeaderPerPdu = kMaxBytesWithHeaderPerPdu / sizeof(uint16_t);

constexpr uint8_t kSmsSubmitSingleType = 0x01;
constexpr uint8_t kSmsSubmitMultipartType = 0x41;
constexpr uint8_t kSmsDeliverSingleType = 0x24;
constexpr uint8_t kSmsDeliverMultipartType = 0x64;
constexpr uint8_t kDcsGsm7 = 0x00;
constexpr uint8_t kDcsUtf16Be = 0x08;
constexpr size_t kConcatUdhBytes = 6U;

void EncodeSmsAddress(std::vector<uint8_t>& dst, const SmsAddress& sender) {
    dst.push_back(sender.size);
    dst.push_back(static_cast<uint8_t>(sender.toa));

    switch (sender.toa) {
    case SmsAddress::TOA::DOMESTIC:
    case SmsAddress::TOA::INTERNATIONAL:
    case SmsAddress::TOA::ALPHANUMERIC: {
        const size_t bytes_to_copy = (sender.size + 1U) / 2U;
        DCHECK(bytes_to_copy <= std::size(sender.data));
        dst.insert(dst.end(), std::begin(sender.data), std::begin(sender.data) + bytes_to_copy);
        return;
    }
    default:
        ABSL_UNREACHABLE();
    }
}

void EncodeSmsHeader(std::vector<uint8_t>& dst, const uint8_t ref_number, const uint8_t pdu_count,
                     const uint8_t pdu_index) {
    dst.push_back(0x05);            // total header length == 5 bytes
    dst.push_back(0x00);            // element id: concatenated message reference number
    dst.push_back(0x03);            // element len: 3 bytes
    dst.push_back(ref_number);      // reference number
    dst.push_back(pdu_count);       // max pdu index
    dst.push_back(pdu_index + 1U);  // current pdu index
}

std::pair<size_t, size_t> CutOnePduGsm7(Utf8Iterator utf8i, size_t remaining_septets) {
    size_t septets_in_this_pdu = 0;
    size_t chars_in_this_pdu = 0;

    for (int32_t unicode; (unicode = utf8i()) >= 0;) {
        const int32_t gsm7 = UnicodeToGsm7(static_cast<uint32_t>(unicode));
        DCHECK(gsm7 >= 0);
        const size_t num_septets = (gsm7 & kGsm7ExtendedBit) ? 2U : 1U;

        if (remaining_septets < num_septets) {
            break;
        }
        remaining_septets -= num_septets;
        septets_in_this_pdu += num_septets;
        ++chars_in_this_pdu;
    }

    return {septets_in_this_pdu, chars_in_this_pdu};
}

Utf8Iterator PackGsm7Septets(std::vector<uint8_t>& dst, Utf8Iterator msgi,
                             size_t msg_chars_in_this_pdu, const unsigned pad_bits) {
    uint32_t shift_register = 0;
    unsigned bits_in_register = pad_bits;

    const auto append7 = [&](const uint8_t x) {
        shift_register |= static_cast<uint32_t>(x) << bits_in_register;
        bits_in_register += 7U;

        while (bits_in_register >= CHAR_BIT) {
            dst.push_back(static_cast<uint8_t>(shift_register));
            shift_register >>= CHAR_BIT;
            bits_in_register -= CHAR_BIT;
        }
    };

    for (; msg_chars_in_this_pdu; --msg_chars_in_this_pdu) {
        const int32_t unicode = msgi();
        int32_t gsm7 = UnicodeToGsm7(static_cast<uint32_t>(unicode));
        DCHECK(gsm7 >= 0);

        // Handle Extended Alphabet (Escape 0x1B + Index)
        if (gsm7 & kGsm7ExtendedBit) {
            append7(0x1BU);             // 1. Pack the ESC code (0x1B)
            gsm7 &= ~kGsm7ExtendedBit;  // 2. Clear the extended bit to get the raw 7-bit index
        }

        append7(static_cast<uint8_t>(gsm7));
    }

    // Flush any remaining bits.
    // Handsets expect trailing bits in the last octet to be 0.
    if (bits_in_register > 0) {
        dst.push_back(static_cast<uint8_t>(shift_register));
    }

    return msgi;
}

bool ParseSmsAddressNumeric(const std::string_view number, SmsAddress& dst) {
    if (number.empty()) {
        return false;
    }

    size_t i = 0;
    // Skip any leading whitespace before checking for '+'
    while (i < number.size() && std::isspace(static_cast<unsigned char>(number[i]))) {
        i++;
    }

    if (i < number.size() && number[i] == '+') {
        dst.toa = SmsAddress::TOA::INTERNATIONAL;
        i++;
    } else {
        dst.toa = SmsAddress::TOA::DOMESTIC;
    }

    size_t digit_count = 0;
    const size_t max_digits = dst.data.size() * 2U;
    std::memset(dst.data.data(), 0, dst.data.size());

    for (; i < number.size(); ++i) {
        const char c = number[i];

        if (std::isspace(static_cast<unsigned char>(c)) || c == '-' || c == '(' || c == ')') {
            continue;
        }

        if (c < '0' || c > '9' || digit_count >= max_digits) {
            return false;
        }

        dst.data[digit_count / 2U] |= static_cast<uint8_t>((c - '0') << ((digit_count % 2U) * 4U));
        digit_count++;
    }

    if (digit_count == 0) {
        return false;
    }

    if (digit_count % 2U) {
        dst.data[digit_count / 2U] |= 0xF0U;
    }

    dst.size = static_cast<uint8_t>(digit_count);
    return true;
}

bool ParseSmsAddressAlphabetic(const std::string_view number, SmsAddress& dst) {
    constexpr size_t kMaxAddressSizeSeptets = 11;

    const int32_t total_septets = CalculateGsm7SizeSeptets(number);
    if ((total_septets < 0) || (static_cast<size_t>(total_septets) > kMaxAddressSizeSeptets)) {
        return false;
    }

    DCHECK(!number.empty());
    const auto [num_septets, num_chars] =
            CutOnePduGsm7(Utf8Iterator(number), static_cast<size_t>(total_septets));

    std::vector<uint8_t> buffer;
    PackGsm7Septets(buffer, Utf8Iterator(number), num_chars, 0);
    if (buffer.size() > dst.data.size()) {
        return false;
    }

    std::fill(dst.data.begin(), dst.data.end(), 0);
    std::copy(buffer.begin(), buffer.end(), dst.data.begin());

    dst.toa = SmsAddress::TOA::ALPHANUMERIC;
    dst.size = static_cast<uint8_t>((num_septets * 7U + 4U - 1U) / 4U);  // Multiple of nibbles
    return true;
}

Utf8Iterator EncodeSmsPduGsm7(std::vector<uint8_t>& dst, Utf8Iterator msgi, const size_t num_pdus,
                              const size_t max_septets_per_pdu, const size_t pdu_index) {
    const auto [msg_septets_in_pdu, msg_chars_in_pdu] = CutOnePduGsm7(msgi, max_septets_per_pdu);

    unsigned pad_bits = 0;
    if (num_pdus > 1U) {
        // 6 bytes of UDH = 48 bits
        constexpr size_t kHeaderBits = kConcatUdhBytes * CHAR_BIT;
        constexpr size_t kHeaderSeptets = (kHeaderBits + 7U - 1U) / 7U;
        pad_bits = static_cast<unsigned>(kHeaderSeptets * 7U - kHeaderBits);
        dst.push_back(static_cast<uint8_t>(kHeaderSeptets + msg_septets_in_pdu));
        EncodeSmsHeader(dst, 0, static_cast<uint8_t>(num_pdus), static_cast<uint8_t>(pdu_index));
    } else {
        dst.push_back(static_cast<uint8_t>(msg_septets_in_pdu));
    }

    return PackGsm7Septets(dst, msgi, msg_chars_in_pdu, pad_bits);
}

struct Utf16Codepoint {
    uint16_t first;
    std::optional<uint16_t> second;

    size_t UnitCount() const { return second.has_value() ? 2U : 1U; }

    void AppendTo(std::vector<uint16_t>& dst) const {
        dst.push_back(first);
        if (second.has_value()) {
            dst.push_back(*second);
        }
    }
};

std::optional<std::pair<std::vector<Utf16Codepoint>, size_t>> DecodeUtf8ToUtf16(
        const std::string_view utf8str) {
    std::vector<Utf16Codepoint> codepoints;
    size_t total_units = 0;

    const auto* cursor = reinterpret_cast<const utf8proc_uint8_t*>(utf8str.data());
    const auto* const end = cursor + utf8str.size();
    while (cursor < end) {
        utf8proc_int32_t raw_cp = 0;
        const utf8proc_ssize_t consumed = ::utf8proc_iterate(cursor, end - cursor, &raw_cp);
        if (consumed <= 0 || raw_cp < 0) {
            return std::nullopt;
        }
        cursor += consumed;

        const auto unicode = static_cast<uint32_t>(raw_cp);
        if (IsValidUcs2(unicode)) {
            codepoints.push_back({static_cast<uint16_t>(unicode), std::nullopt});
            ++total_units;
            continue;
        }
        if (unicode >= 0x10000U && unicode <= 0x10FFFFU) {
            const uint32_t adjusted = unicode - 0x10000U;
            const auto high = static_cast<uint16_t>(0xD800U + (adjusted >> 10U));
            const auto low = static_cast<uint16_t>(0xDC00U + (adjusted & 0x3FFU));
            codepoints.push_back({high, low});
            total_units += 2U;
            continue;
        }
        return std::nullopt;
    }

    return std::pair{std::move(codepoints), total_units};
}

std::optional<std::vector<std::vector<uint16_t>>> ChunkUtf16Units(const std::string_view utf8str) {
    const auto decoded = DecodeUtf8ToUtf16(utf8str);
    if (!decoded.has_value()) {
        return std::nullopt;
    }
    const auto& [codepoints, total_units] = *decoded;

    if (total_units <= kMaxUtf16UnitsPerPdu) {
        std::vector<uint16_t> single_chunk;
        single_chunk.reserve(total_units);
        for (const Utf16Codepoint& cp : codepoints) {
            cp.AppendTo(single_chunk);
        }
        return std::vector<std::vector<uint16_t>>{std::move(single_chunk)};
    }

    std::vector<std::vector<uint16_t>> chunks;
    std::vector<uint16_t> current;
    current.reserve(kMaxUtf16UnitsWithHeaderPerPdu);
    for (const Utf16Codepoint& cp : codepoints) {
        if (current.size() + cp.UnitCount() > kMaxUtf16UnitsWithHeaderPerPdu) {
            chunks.push_back(std::move(current));
            current.clear();
            current.reserve(kMaxUtf16UnitsWithHeaderPerPdu);
        }
        cp.AppendTo(current);
    }
    if (!current.empty()) {
        chunks.push_back(std::move(current));
    }
    return chunks;
}

void EncodeUtf16Chunk(std::vector<uint8_t>& dst, const std::vector<uint16_t>& units,
                      const size_t num_pdus, const size_t pdu_index) {
    const size_t payload_bytes = units.size() * sizeof(uint16_t);
    if (num_pdus > 1U) {
        dst.push_back(static_cast<uint8_t>(kConcatUdhBytes + payload_bytes));
        EncodeSmsHeader(dst, 0, static_cast<uint8_t>(num_pdus), static_cast<uint8_t>(pdu_index));
    } else {
        dst.push_back(static_cast<uint8_t>(payload_bytes));
    }

    for (const uint16_t unit : units) {
        dst.push_back(static_cast<uint8_t>(unit >> CHAR_BIT));
        dst.push_back(static_cast<uint8_t>(unit & 0xFFU));
    }
}

uint8_t EncodeBcdByte(const int value) {
    const int clamped = ((value % 100) + 100) % 100;
    return static_cast<uint8_t>(((clamped % 10) << 4U) | ((clamped / 10) & 0x0FU));
}

void EncodeServiceCentreTimestampUtc(std::vector<uint8_t>& dst, const absl::Time timestamp) {
    const absl::CivilSecond cs = absl::ToCivilSecond(timestamp, absl::UTCTimeZone());
    dst.push_back(EncodeBcdByte(static_cast<int>(cs.year() % 100)));
    dst.push_back(EncodeBcdByte(cs.month()));
    dst.push_back(EncodeBcdByte(cs.day()));
    dst.push_back(EncodeBcdByte(cs.hour()));
    dst.push_back(EncodeBcdByte(cs.minute()));
    dst.push_back(EncodeBcdByte(cs.second()));
    dst.push_back(0x00);  // UTC timezone offset (0 quarter-hours)
}

enum class PduDirection : uint8_t {
    kSubmit,
    kDeliver,
};

void EncodePduEnvelope(std::vector<uint8_t>& dst, const PduDirection direction,
                       const uint8_t message_reference, const SmsAddress& address,
                       const size_t num_pdus, const Encoding encoding, const absl::Time timestamp) {
    // 1. SCA (Service Center Address): 00 means use default from SIM/Modem.
    dst.push_back(0x00);

    // 2. PDU-Type (with UDHI bit 0x40 when multipart).
    if (direction == PduDirection::kSubmit) {
        dst.push_back((num_pdus > 1U) ? kSmsSubmitMultipartType : kSmsSubmitSingleType);
        dst.push_back(message_reference);
    } else {
        dst.push_back((num_pdus > 1U) ? kSmsDeliverMultipartType : kSmsDeliverSingleType);
    }

    // 3. Address (DA for SUBMIT, OA for DELIVER), PID (0x00), and DCS.
    EncodeSmsAddress(dst, address);
    dst.push_back(0x00);
    dst.push_back((encoding == Encoding::GSM7) ? kDcsGsm7 : kDcsUtf16Be);

    // 4. SCTS is present on SMS-DELIVER only.
    if (direction == PduDirection::kDeliver) {
        EncodeServiceCentreTimestampUtc(dst, timestamp);
    }
}

absl::StatusOr<std::vector<SmsPdu>> EncodeSmsPdusFromUtf8Impl(const PduDirection direction,
                                                              const std::string_view sender,
                                                              const std::string_view message,
                                                              const absl::Time timestamp) {
    auto address = ParseSmsAddress(sender);
    if (!address.ok()) {
        return address.status();
    }

    if (message.empty() || CalculateGsm7SizeSeptets(message) >= 0) {
        const int32_t num_septets = message.empty() ? 0 : CalculateGsm7SizeSeptets(message);
        const size_t septets_per_pdu = (static_cast<size_t>(num_septets) <= kMaxSeptetsPerPdu)
                                               ? kMaxSeptetsPerPdu
                                               : kMaxSeptetsWithHeaderPerPdu;
        const size_t num_pdus = (static_cast<size_t>(num_septets) <= kMaxSeptetsPerPdu)
                                        ? 1U
                                        : CalculateGsm7NumPdus(message, septets_per_pdu);
        if (num_pdus > kMaxMultipartPdus) {
            return absl::InvalidArgumentError(
                    absl::StrCat("Failed to encode SMS message: message requires ", num_pdus,
                                 " concatenated GSM-7 PDUs, exceeding the 3GPP maximum of ",
                                 kMaxMultipartPdus, ". Shorten the SMS message text."));
        }

        std::vector<SmsPdu> pdus(num_pdus);
        Utf8Iterator msgi(message);
        for (size_t i = 0; i < num_pdus; ++i) {
            EncodePduEnvelope(pdus[i].data, direction, /*message_reference=*/0, *address, num_pdus,
                              Encoding::GSM7, timestamp);
            msgi = EncodeSmsPduGsm7(pdus[i].data, msgi, num_pdus, septets_per_pdu, i);
        }
        return pdus;
    }

    const auto utf16_chunks = ChunkUtf16Units(message);
    if (!utf16_chunks.has_value()) {
        return absl::InvalidArgumentError(
                "Failed to encode SMS message: message contains invalid UTF-8 or unrepresentable "
                "Unicode codepoints. Provide valid UTF-8 text.");
    }
    const size_t num_pdus = utf16_chunks->size();
    if (num_pdus > kMaxMultipartPdus) {
        return absl::InvalidArgumentError(
                absl::StrCat("Failed to encode SMS message: message requires ", num_pdus,
                             " concatenated UTF-16 PDUs, exceeding the 3GPP maximum of ",
                             kMaxMultipartPdus, ". Shorten the SMS message text."));
    }

    std::vector<SmsPdu> pdus(num_pdus);
    for (size_t i = 0; i < num_pdus; ++i) {
        EncodePduEnvelope(pdus[i].data, direction, /*message_reference=*/0, *address, num_pdus,
                          Encoding::UCS2, timestamp);
        EncodeUtf16Chunk(pdus[i].data, (*utf16_chunks)[i], num_pdus, i);
    }
    return pdus;
}

}  // namespace

absl::StatusOr<SmsAddress> ParseSmsAddress(const std::string_view str) {
    if (str.empty()) {
        return absl::InvalidArgumentError(
                "Failed to parse SMS address: sender number is empty. Provide a non-empty GSM "
                "phone number or alphanumeric sender ID (up to 11 GSM-7 septets).");
    }

    SmsAddress address;
    if (ParseSmsAddressNumeric(str, address)) {
        return address;
    }
    if (ParseSmsAddressAlphabetic(str, address)) {
        return address;
    }
    return absl::InvalidArgumentError(absl::StrCat(
            "Failed to parse SMS address '", str,
            "': expected up to 20 digits (with optional leading '+') or an alphanumeric GSM-7 "
            "sender ID of up to 11 septets."));
}

absl::StatusOr<std::vector<SmsPdu>> SmsPdusFromUtf8(const std::string_view sender,
                                                    const std::string_view message) {
    return EncodeSmsPdusFromUtf8Impl(PduDirection::kSubmit, sender, message, absl::UnixEpoch());
}

absl::StatusOr<std::vector<SmsPdu>> SmsDeliverPdusFromUtf8(const std::string_view sender,
                                                           const std::string_view message,
                                                           const absl::Time timestamp) {
    return EncodeSmsPdusFromUtf8Impl(PduDirection::kDeliver, sender, message, timestamp);
}

absl::StatusOr<std::vector<SmsPdu>> SmsPdusFromBinary(std::vector<uint8_t> binary) {
    SmsPdu pdu = {.data = std::move(binary)};
    std::vector<SmsPdu> pdus = {std::move(pdu)};
    return pdus;
}

size_t CalculateGsm7NumPdus(const std::string_view message, const size_t septets_per_pdu) {
    DCHECK(septets_per_pdu >= 2);

    size_t num_pdus = 0;
    size_t remaining_septets = 0;

    Utf8Iterator utf8i(message);
    for (int32_t unicode; (unicode = utf8i()) >= 0;) {
        const int32_t gsm7 = UnicodeToGsm7(static_cast<uint32_t>(unicode));
        DCHECK(gsm7 >= 0);
        const size_t num_septets = (gsm7 & kGsm7ExtendedBit) ? 2U : 1U;

        if (remaining_septets >= num_septets) {
            remaining_septets -= num_septets;
        } else {
            ++num_pdus;
            remaining_septets = septets_per_pdu - num_septets;
        }
    }

    return num_pdus;
}

}  // namespace goldfish::gsm
