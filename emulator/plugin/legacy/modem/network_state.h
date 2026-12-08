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
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace goldfish::legacy {

/**
 * @brief 3GPP TS 27.007 network registration states for `+CREG` and `+CGREG`.
 */
enum class RegistrationState : uint8_t {
    kUnregistered = 0,  ///< Not registered, not searching.
    kHome = 1,          ///< Registered, home network.
    kSearching = 2,     ///< Not registered, searching.
    kDenied = 3,        ///< Registration denied.
    kUnknown = 4,       ///< Unknown state.
    kRoaming = 5,       ///< Registered, roaming.
};

/**
 * @brief Android `RIL_RadioTechnology` values emitted as hex in `+CGREG`.
 */
enum class DataNetworkType : uint8_t {
    kUnknown = 0,  ///< Unknown technology.
    kGprs = 1,     ///< GPRS.
    kEdge = 2,     ///< EDGE.
    kUmts = 3,     ///< UMTS.
    kHsdpa = 9,    ///< HSDPA.
    kHsupa = 10,   ///< HSUPA.
    kHspa = 11,    ///< HSPA.
    kLte = 14,     ///< LTE (`0x000e`).
    kHspap = 15,   ///< HSPAP (`0x000f`).
    kNr = 20,      ///< 5G NR (`0x0014`).
};

/**
 * @brief Discrete signal-strength profiles for 13-field `+CSQ` output.
 */
enum class SignalQuality : uint8_t {
    kNone = 0,      ///< No usable signal.
    kPoor = 1,      ///< Weak signal.
    kModerate = 2,  ///< Default emulator signal level.
    kGood = 3,      ///< Strong signal.
    kGreat = 4,     ///< Maximum signal.
};

/**
 * @brief Emulated network registration, operator, technology, and signal state.
 *
 * Implements the legacy Goldfish AT dialect for `+CTEC`, `+CREG`, `+CGREG`,
 * `+COPS`, `+CSQ`, and static CDMA shims (`+CCSS`, `+WRMP`, `+WPRL`, `+WSOS`).
 *
 * Not thread-safe; callers must hold `LegacyModem::mu_`.
 */
class NetworkState final {
  public:
    /**
     * @brief Constructs default home-registered LTE network state on PLMN 310260.
     */
    NetworkState() = default;

    /**
     * @brief Handles `AT+CTEC=?`, `AT+CTEC?`, and `AT+CTEC=<tech>[,"<mask>"]`.
     *
     * @param args Text immediately following `"+CTEC"`.
     * @return AT response without trailing CR.
     */
    std::string HandleTechnology(std::string_view args);

    /**
     * @brief Handles `AT+CREG=?`, `AT+CREG?`, and `AT+CREG=<0|1|2>`.
     *
     * @param args Text immediately following `"+CREG"`.
     * @param answered_query Optional output flag set true on `+CREG?`.
     * @return AT response without trailing CR.
     */
    std::string HandleVoiceRegistration(std::string_view args, bool* answered_query);

    /**
     * @brief Handles `AT+CGREG=?`, `AT+CGREG?`, and `AT+CGREG=<0|1|2>`.
     *
     * @param args Text immediately following `"+CGREG"`.
     * @param phys_channel_cfg_enabled True if guest enabled `%CGFPCCFG=1` (API 30).
     * @param answered_query Optional output flag set true on `+CGREG?`.
     * @return AT response without trailing CR.
     */
    std::string HandleDataRegistration(std::string_view args, bool phys_channel_cfg_enabled,
                                       bool* answered_query);

    /**
     * @brief Handles compound `AT+COPS=3,0;+COPS?;+COPS=3,1;+COPS?;+COPS=3,2;+COPS?`.
     *
     * Updates the stored operator format to numeric (`2`) when an active
     * operator is returned, matching the trailing `+COPS=3,2` clause.
     *
     * @param radio_on True when `+CFUN` radio power is on.
     * @return Three `+COPS:` lines followed by OK, or `+CME ERROR: 30`.
     */
    std::string HandleOperatorCompoundQuery(bool radio_on);

    /**
     * @brief Handles `AT+COPS?`, `AT+COPS=?`, and `AT+COPS=<mode>[,...]`.
     *
     * @param args Text immediately following `"+COPS"`.
     * @param radio_on True when `+CFUN` radio power is on.
     * @return AT response without trailing CR.
     */
    std::string HandleOperatorSelection(std::string_view args, bool radio_on);

    /**
     * @brief Formats the `+CSQ: ...` line (without trailing CR or OK).
     *
     * @return 13-field profile line or 12-field raw RSSI line.
     */
    std::string FormatSignalStrengthLine() const;

    /**
     * @brief Handles static CDMA shims (`+CCSS`, `+WRMP`, `+WPRL`, `+WSOS`).
     *
     * @param cmd AT command after stripping `"AT"`.
     * @return Response string if handled, or `std::nullopt` if not a CDMA shim.
     */
    std::optional<std::string> HandleCdmaShim(std::string_view cmd);

    /**
     * @brief Updates voice registration state and returns any unsolicited `+CREG:`.
     *
     * @param state New voice registration state.
     * @return Unsolicited CR-terminated `+CREG:` line if reporting is enabled.
     */
    std::optional<std::string> SetVoiceRegistration(RegistrationState state);

    /**
     * @brief Updates data registration state and returns any unsolicited `+CGREG:`.
     *
     * @param state New data registration state.
     * @param phys_channel_cfg_enabled True if guest enabled `%CGFPCCFG=1`.
     * @return Unsolicited CR-terminated `+CGREG:` line if reporting is enabled.
     */
    std::optional<std::string> SetDataRegistration(RegistrationState state,
                                                   bool phys_channel_cfg_enabled);

    /**
     * @brief Switches signal output to a named signal quality profile.
     *
     * @param quality Profile level (`kNone`..`kGreat`).
     */
    void SetSignalQuality(SignalQuality quality);

    /**
     * @brief Switches signal output to raw GSM RSSI/BER mode.
     *
     * Out-of-range values (`rssi` outside `0..31`, `ber` outside `0..7`) are
     * clamped to `99` (unknown per 3GPP TS 27.007).
     *
     * @param rssi GSM RSSI (`0..31`, or `99` for unknown).
     * @param ber GSM bit error rate (`0..7`, or `99` for unknown).
     */
    void SetRawSignalStrength(int rssi, int ber);

    /**
     * @brief Returns the effective data RAT (downgrading NR to LTE unless enabled).
     *
     * @param phys_channel_cfg_enabled True if guest enabled `%CGFPCCFG=1`.
     * @return Effective `DataNetworkType`.
     */
    DataNetworkType EffectiveDataNetwork(bool phys_channel_cfg_enabled) const;

    /**
     * @brief Sets the requested data network technology.
     *
     * @param type New `DataNetworkType`.
     */
    void SetDataNetworkType(DataNetworkType type) { data_network_ = type; }

  private:
    struct OperatorInfo {
        std::string long_name;
        std::string short_name;
        std::string numeric;
    };

    std::string HandleManualOperatorSelection(std::span<const std::string_view> parts);
    const OperatorInfo* ActiveOperator(bool radio_on) const;

    std::array<OperatorInfo, 2U> operators_ = {{
        {"Android", "Android", "310260"},
        {"TelKila", "TelKila", "310295"},
    }};
    uint32_t preferred_mask_ = 0x0FU;
    uint16_t area_code_ = 3U;
    uint16_t cell_id_ = 91U;
    uint8_t technology_ = 0U;
    uint8_t voice_mode_ = 2U;
    uint8_t data_mode_ = 2U;
    uint8_t cops_selection_mode_ = 0U;
    uint8_t cops_format_ = 2U;
    uint8_t raw_rssi_ = 12U;
    uint8_t raw_ber_ = 4U;
    uint8_t cdma_sub_source_ = 1U;
    uint8_t cdma_roaming_pref_ = 2U;
    RegistrationState voice_state_ = RegistrationState::kHome;
    RegistrationState data_state_ = RegistrationState::kHome;
    DataNetworkType data_network_ = DataNetworkType::kLte;
    SignalQuality signal_quality_ = SignalQuality::kModerate;
    bool use_signal_profile_ = true;
};

}  // namespace goldfish::legacy
