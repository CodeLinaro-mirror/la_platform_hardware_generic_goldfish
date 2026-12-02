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

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "network_state.h"

namespace goldfish::legacy {

/**
 * @brief Supported 3GPP TS 27.007 PDP types for `+CGDCONT`.
 */
enum class PdpType : uint8_t {
    kIp = 0,      ///< IPv4 (`"IP"`).
    kIpv6 = 1,    ///< IPv6 (`"IPV6"`).
    kIpv4v6 = 2,  ///< Dual-stack IPv4/IPv6 (`"IPV4V6"`).
    kPpp = 3,     ///< Point-to-Point Protocol (`"PPP"`).
};

/**
 * @brief Emulated PDP data context table for legacy Android RILs (API 24-30).
 *
 * Tracks up to `kMaxDataContexts` (4) active PDP contexts (`+CGDCONT`,
 * `+CGACT`, `+CGQREQ`, `+CGQMIN`, `ATD*99***<cid>#`) and formats API 30
 * `%CGFPCCFG:` physical channel configuration lines for active contexts.
 *
 * Not thread-safe; callers must hold `LegacyModem::mu_`.
 */
class DataContexts final {
  public:
    /// Maximum number of concurrent PDP contexts (1-based IDs `1..4`).
    static constexpr size_t kMaxDataContexts = 4U;

    /**
     * @brief Constructs an empty PDP context table.
     *
     * @param legacy_wifi True when legacy guest WiFi (`qemu.wifi=1`) is enabled;
     *        selects `192.168.200.2/24` instead of `10.0.2.15/24` in `+CGDCONT?`.
     */
    explicit DataContexts(bool legacy_wifi);

    /**
     * @brief Handles `AT+CGDCONT=?`, `AT+CGDCONT?`, and `AT+CGDCONT=<id>,...`.
     *
     * @param args Text immediately following `"+CGDCONT"`.
     * @return AT response without trailing CR.
     */
    std::string HandleDefineContext(std::string_view args);

    /**
     * @brief Handles `AT+CGACT?` and `AT+CGACT=<state>[,<cid>]`.
     *
     * @param args Text immediately following `"+CGACT"`.
     * @return AT response without trailing CR.
     */
    std::string HandleActivateContext(std::string_view args);

    /**
     * @brief Handles `ATD*99#` and `ATD*99***<cid>#` packet data dial commands.
     *
     * @param dial_args Text immediately following `"D"`.
     * @param activated Optional output, written for a recognized dial string:
     *        whether the dialed context is active (for `*99#`, whether any
     *        context is).
     * @return `"OK"` for recognized data dial strings, or `"ERROR: BAD COMMAND"`.
     */
    std::string HandleDataDial(std::string_view dial_args, bool* activated) const;

    /**
     * @brief Formats `%CGFPCCFG:` lines for all active contexts (API 30).
     *
     * Each returned line is terminated with CR (`0x0D`) so it can be prepended
     * directly ahead of `+CSQ:`. Returns an empty string when no contexts are
     * active.
     *
     * @param effective_rat Effective Android data network technology (e.g. LTE or 5G NR).
     * @return Concatenated CR-terminated `%CGFPCCFG:` lines, or empty string.
     */
    std::string FormatPhysicalChannelConfigs(DataNetworkType effective_rat) const;

  private:
    struct Context {
        PdpType type = PdpType::kIp;
        std::string apn;
        bool active = false;
    };

    void SetContextActive(std::optional<size_t> index, bool activate);
    std::string_view AddressForType(PdpType type) const;

    std::array<std::optional<Context>, kMaxDataContexts> contexts_;
    bool legacy_wifi_ = false;
};

}  // namespace goldfish::legacy
