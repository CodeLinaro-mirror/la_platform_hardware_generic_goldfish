// Copyright (C) 2026 The Android Open Source Project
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

#include "goldfish/audio/pcm_format.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace goldfish::audio {
namespace {

int32_t RoundToInt32(float scaled) {
    return static_cast<int32_t>(scaled + std::copysign(0.5F, scaled));
}

float ClampFloat(float val, float lo, float hi) {
    return std::max(std::min(val, hi), lo);
}

uint8_t EncodeS8(float sample) {
    const float clamped = ClampFloat(sample * 128.0F, -128.0F, 127.0F);
    const auto v = static_cast<int8_t>(RoundToInt32(clamped));
    return std::bit_cast<uint8_t>(v);
}

uint8_t EncodeU8(float sample) {
    return static_cast<uint8_t>(EncodeS8(sample) ^ 0x80U);
}

uint16_t EncodeS16(float sample) {
    const float clamped = ClampFloat(sample * 32768.0F, -32768.0F, 32767.0F);
    const auto s = static_cast<int16_t>(RoundToInt32(clamped));
    return std::bit_cast<uint16_t>(s);
}

uint16_t EncodeU16(float sample) {
    return static_cast<uint16_t>(EncodeS16(sample) ^ 0x8000U);
}

uint32_t EncodeS32(float sample) {
    if (sample >= 1.0F) {
        return 0x7fffffffU;
    }
    const float clamped = std::max(sample * 2147483648.0F, -2147483648.0F);
    return std::bit_cast<uint32_t>(RoundToInt32(clamped));
}

uint32_t EncodeU32(float sample) {
    return EncodeS32(sample) ^ 0x80000000U;
}

uint32_t EncodeF32(float sample) {
    return std::bit_cast<uint32_t>(ClampFloat(sample, -1.0F, 1.0F));
}

template <typename Word>
void WriteSampleWord(Word raw, bool swap_endian, uint8_t* dst) {
    if constexpr (sizeof(Word) > 1) {
        if (swap_endian) {
            raw = std::byteswap(raw);
        }
    }
    std::memcpy(dst, &raw, sizeof(Word));
}

template <bool kSwapEndian, auto kEncodeSample>
void EncodeSamplesLoop(const float* samples, size_t sample_count, uint8_t* dst) {
    using Word = decltype(kEncodeSample(0.0F));
    for (size_t i = 0; i < sample_count; ++i) {
        WriteSampleWord<Word>(kEncodeSample(samples[i]), kSwapEndian, dst + i * sizeof(Word));
    }
}

template <auto kEncodeSample>
void DispatchEndianSamplesLoop(bool swap_endian, const float* samples, size_t sample_count,
                               uint8_t* dst) {
    if (swap_endian) {
        EncodeSamplesLoop<true, kEncodeSample>(samples, sample_count, dst);
    } else {
        EncodeSamplesLoop<false, kEncodeSample>(samples, sample_count, dst);
    }
}

}  // namespace

void EncodeGuestSample(GuestPcmFormat format, bool swap_endian, float sample, uint8_t* dst) {
    switch (format) {
    case GuestPcmFormat::kS8:
        WriteSampleWord(EncodeS8(sample), /*swap_endian=*/false, dst);
        return;
    case GuestPcmFormat::kU8:
        WriteSampleWord(EncodeU8(sample), /*swap_endian=*/false, dst);
        return;
    case GuestPcmFormat::kS16:
        WriteSampleWord(EncodeS16(sample), swap_endian, dst);
        return;
    case GuestPcmFormat::kU16:
        WriteSampleWord(EncodeU16(sample), swap_endian, dst);
        return;
    case GuestPcmFormat::kS32:
        WriteSampleWord(EncodeS32(sample), swap_endian, dst);
        return;
    case GuestPcmFormat::kU32:
        WriteSampleWord(EncodeU32(sample), swap_endian, dst);
        return;
    case GuestPcmFormat::kF32:
        WriteSampleWord(EncodeF32(sample), swap_endian, dst);
        return;
    }
}

void EncodeGuestSamples(const GuestAudioConfig& config, const float* samples, size_t sample_count,
                        uint8_t* dst) {
    const bool swap_endian = config.big_endian != (std::endian::native == std::endian::big);
    switch (config.format) {
    case GuestPcmFormat::kS8:
        EncodeSamplesLoop<false, EncodeS8>(samples, sample_count, dst);
        return;
    case GuestPcmFormat::kU8:
        EncodeSamplesLoop<false, EncodeU8>(samples, sample_count, dst);
        return;
    case GuestPcmFormat::kS16:
        DispatchEndianSamplesLoop<EncodeS16>(swap_endian, samples, sample_count, dst);
        return;
    case GuestPcmFormat::kU16:
        DispatchEndianSamplesLoop<EncodeU16>(swap_endian, samples, sample_count, dst);
        return;
    case GuestPcmFormat::kS32:
        DispatchEndianSamplesLoop<EncodeS32>(swap_endian, samples, sample_count, dst);
        return;
    case GuestPcmFormat::kU32:
        DispatchEndianSamplesLoop<EncodeU32>(swap_endian, samples, sample_count, dst);
        return;
    case GuestPcmFormat::kF32:
        DispatchEndianSamplesLoop<EncodeF32>(swap_endian, samples, sample_count, dst);
        return;
    }
}

void FillSourceSilence(SampleFormat format, void* dst, size_t byte_count) {
    if (byte_count == 0) {
        return;
    }
    const int fill = (format == SampleFormat::kU8) ? 0x80 : 0x00;
    std::memset(dst, fill, byte_count);
}

void FillGuestSilence(GuestPcmFormat format, bool big_endian, void* dst, size_t byte_count) {
    if (byte_count == 0) {
        return;
    }
    auto* out = static_cast<uint8_t*>(dst);
    switch (format) {
    case GuestPcmFormat::kU8:
        std::memset(out, 0x80, byte_count);
        return;
    case GuestPcmFormat::kS8:
    case GuestPcmFormat::kS16:
    case GuestPcmFormat::kS32:
    case GuestPcmFormat::kF32:
        std::memset(out, 0x00, byte_count);
        return;
    case GuestPcmFormat::kU16: {
        const uint8_t hi = big_endian ? 0x80 : 0x00;
        const uint8_t lo = big_endian ? 0x00 : 0x80;
        size_t i = 0;
        for (; i + 1 < byte_count; i += 2) {
            out[i] = hi;
            out[i + 1] = lo;
        }
        if (i < byte_count) {
            out[i] = 0;
        }
        return;
    }
    case GuestPcmFormat::kU32: {
        const std::array<uint8_t, 4> pattern =
                big_endian ? std::array<uint8_t, 4>{0x80, 0x00, 0x00, 0x00}
                           : std::array<uint8_t, 4>{0x00, 0x00, 0x00, 0x80};
        size_t i = 0;
        for (; i + 3 < byte_count; i += 4) {
            std::memcpy(out + i, pattern.data(), pattern.size());
        }
        for (; i < byte_count; ++i) {
            out[i] = 0;
        }
        return;
    }
    }
}

void ScaleGuestPcmBuffer(GuestPcmFormat format, bool big_endian, float gain, void* buffer,
                         size_t byte_count) {
    if (byte_count == 0 || buffer == nullptr || gain == 1.0F) {
        return;
    }
    if (!std::isfinite(gain) || gain <= 0.0F) {
        FillGuestSilence(format, big_endian, buffer, byte_count);
        return;
    }

    auto* bytes = static_cast<uint8_t*>(buffer);
    const size_t bps = BytesPerGuestSample(format);
    const size_t sample_count = byte_count / bps;
    const bool swap_endian = big_endian != (std::endian::native == std::endian::big);

    for (size_t i = 0; i < sample_count; ++i) {
        uint8_t* sample_ptr = bytes + i * bps;
        float decoded = 0.0F;
        switch (format) {
        case GuestPcmFormat::kS8: {
            int8_t s = 0;
            std::memcpy(&s, sample_ptr, sizeof(s));
            decoded = static_cast<float>(s) * (1.0F / 128.0F);
            break;
        }
        case GuestPcmFormat::kU8: {
            decoded = static_cast<float>(static_cast<int>(*sample_ptr) - 128) * (1.0F / 128.0F);
            break;
        }
        case GuestPcmFormat::kS16: {
            uint16_t raw = 0;
            std::memcpy(&raw, sample_ptr, sizeof(raw));
            if (swap_endian) {
                raw = std::byteswap(raw);
            }
            decoded = static_cast<float>(std::bit_cast<int16_t>(raw)) * (1.0F / 32768.0F);
            break;
        }
        case GuestPcmFormat::kU16: {
            uint16_t raw = 0;
            std::memcpy(&raw, sample_ptr, sizeof(raw));
            if (swap_endian) {
                raw = std::byteswap(raw);
            }
            decoded = static_cast<float>(static_cast<int32_t>(raw) - 32768) * (1.0F / 32768.0F);
            break;
        }
        case GuestPcmFormat::kS32: {
            uint32_t raw = 0;
            std::memcpy(&raw, sample_ptr, sizeof(raw));
            if (swap_endian) {
                raw = std::byteswap(raw);
            }
            const auto scaled = std::llround(static_cast<double>(std::bit_cast<int32_t>(raw)) *
                                             static_cast<double>(gain));
            const auto s = static_cast<int32_t>(std::clamp(scaled, -2147483648LL, 2147483647LL));
            WriteSampleWord(std::bit_cast<uint32_t>(s), swap_endian, sample_ptr);
            continue;
        }
        case GuestPcmFormat::kU32: {
            uint32_t raw = 0;
            std::memcpy(&raw, sample_ptr, sizeof(raw));
            if (swap_endian) {
                raw = std::byteswap(raw);
            }
            const auto centered = static_cast<int64_t>(raw) - 2147483648LL;
            const auto scaled =
                    std::llround(static_cast<double>(centered) * static_cast<double>(gain)) +
                    2147483648LL;
            const auto u = static_cast<uint32_t>(std::clamp(scaled, 0LL, 4294967295LL));
            WriteSampleWord(u, swap_endian, sample_ptr);
            continue;
        }
        case GuestPcmFormat::kF32: {
            uint32_t raw = 0;
            std::memcpy(&raw, sample_ptr, sizeof(raw));
            if (swap_endian) {
                raw = std::byteswap(raw);
            }
            const float f = std::bit_cast<float>(raw);
            decoded = std::isnan(f) ? 0.0F : f;
            break;
        }
        }
        EncodeGuestSample(format, swap_endian, decoded * gain, sample_ptr);
    }
}

}  // namespace goldfish::audio
