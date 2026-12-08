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
#include <span>
#include <string>
#include <string_view>

namespace goldfish::legacy {

/**
 * @brief Lock and presence state of the emulated GSM SIM card.
 */
enum class SimStatus : uint8_t {
    kAbsent = 0,                  ///< No SIM card inserted.
    kNotReady = 1,                ///< SIM card initializing.
    kReady = 2,                   ///< SIM ready for normal operations.
    kPin = 3,                     ///< Waiting for SIM PIN (`CHV1`).
    kPuk = 4,                     ///< Waiting for SIM PUK (`UNBLOCK CHV1`).
    kNetworkPersonalization = 5,  ///< Waiting for network unlock code.
};

/**
 * @brief Emulated GSM 11.11 / ISO 7816-4 SIM card for legacy Android RILs.
 *
 * Implements the AT commands issued by Android API 24-30 RILs for SIM status,
 * PIN/PUK management (`+CPIN`), IMSI (`+CIMI`), GSM 11.11 file access
 * (`+CRSM`), GSM authentication (`+CSIM`), carrier restrictions (`+CRRSTR`),
 * and UICC logical channels (`+CCHO`, `+CCHC`, `+CGLA`).
 *
 * Not thread-safe; callers must hold `LegacyModem::mu_`.
 */
class SimCard final {
  public:
    /// Total number of logical channel slots (channel 0 is the basic channel).
    static constexpr size_t kMaxLogicalChannels = 16U;

    /**
     * @brief Constructs a SIM card with default emulator identity and files.
     *
     * @param present Whether a SIM card is inserted initially (`kReady` vs `kAbsent`).
     * @param base_port Emulator console port used to synthesize default MSISDN
     *        `+1555521<port % 10000>`.
     */
    SimCard(bool present, int base_port);

    /**
     * @brief Handles `AT+CPIN?`.
     *
     * @return AT response without trailing CR.
     */
    std::string HandlePinQuery() const;

    /**
     * @brief Handles `AT+CPIN=<args>` (PIN unlock, PUK unlock, or PIN change).
     *
     * @param args Text after `"+CPIN="`.
     * @return AT response without trailing CR (includes `"+CPIN: READY"` on success).
     */
    std::string HandlePinCommand(std::string_view args);

    /**
     * @brief Handles `AT+CIMI`.
     *
     * @param succeeded Optional output flag set to true when the IMSI was returned.
     * @return AT response without trailing CR.
     */
    std::string HandleImsi(bool* succeeded) const;

    /**
     * @brief Handles `AT+CRSM=<cmd>,<fid>,<p1>,<p2>,<p3>[,<data>]`.
     *
     * @param args Text after `"+CRSM="`.
     * @return AT response without trailing CR.
     */
    std::string HandleCrsm(std::string_view args);

    /**
     * @brief Handles `AT+CSIM=<len>,"<hex>"` GSM authentication requests.
     *
     * @param args Text after `"+CSIM="`.
     * @return AT response without trailing CR.
     */
    std::string HandleCsim(std::string_view args) const;

    /**
     * @brief Handles `AT+CRRSTR=<allow>,<excl>` carrier restriction updates.
     *
     * @param args Text after `"+CRRSTR="`.
     * @return AT response without trailing CR.
     */
    std::string HandleCarrierRestrictions(std::string_view args);

    /**
     * @brief Handles `AT+CCHO=<aid>` to open a logical channel (1..15).
     *
     * @param args Application identifier hex string after `"+CCHO="`.
     * @return Numeric channel ID followed by OK, or `+CME ERROR`.
     */
    std::string HandleOpenLogicalChannel(std::string_view args);

    /**
     * @brief Handles `AT+CCHC=<channel>` to close a logical channel (1..15).
     *
     * @param args Channel number text after `"+CCHC="`.
     * @return `"+CCHC\rOK"` or `"+CME ERROR: 21"`.
     */
    std::string HandleCloseLogicalChannel(std::string_view args);

    /**
     * @brief Handles `AT+CGLA=<channel>,<len>,<apdu_hex>` APDU transmission.
     *
     * Always emits a third comma-separated field (`""` when there is no
     * payload) because API 26-29 guest RILs (`requestSimTransmitApduChannel`)
     * leave `RIL_SIM_IO_Response::simResponse` uninitialized on the stack when
     * `at_tok_hasmore()` returns false.
     *
     * @param args Text after `"+CGLA="`.
     * @return `"+CGLA: <sw1>,<sw2>,<hex_or_empty_quotes>\rOK"` or `"+CME ERROR: ..."`.
     */
    std::string HandleTransmitLogicalChannel(std::string_view args);

    /**
     * @brief Returns the current SIM status.
     *
     * @return Current `SimStatus`.
     */
    SimStatus status() const { return status_; }

    /**
     * @brief Updates the SIM lock/presence state directly (for tests and host control).
     *
     * @param status New `SimStatus`.
     */
    void SetStatus(SimStatus status);

    /**
     * @brief Returns whether carrier restrictions are currently active.
     *
     * @return True when `+CRRSTR` set a non-zero allowed or excluded carrier count.
     */
    bool IsCarrierRestricted() const { return carrier_restricted_; }

  private:
    static constexpr uint16_t kMasterFileId = 0x3F00U;

    struct LogicalChannel {
        std::string aid;
        uint16_t selected_fid = kMasterFileId;
        bool open = false;
    };

    std::string HandleGetResponse(int file_id, int p1, int p2, int p3) const;
    std::string HandleReadBinary(int file_id, int p1, int p2, int p3) const;
    std::string HandleReadRecord(int file_id, int p1, int p2, int p3) const;
    std::string HandleUpdateBinary(int file_id, int p1, int p2, int p3, std::string_view data_hex);
    std::string HandleUpdateRecord(int file_id, int p1, int p2, int p3, std::string_view data_hex);
    std::string HandleStatus(int file_id, int p1, int p2, int p3) const;

    std::string HandleApduGetData(size_t channel, uint8_t apdu_class, uint8_t p1, uint8_t p2) const;
    std::string HandleApduSelect(size_t channel, uint8_t apdu_class, uint8_t p1, uint8_t p2,
                                 std::span<const uint8_t> apdu);
    std::string HandleApduReadBinary(size_t channel, uint8_t apdu_class, uint8_t p1, uint8_t p2,
                                     std::span<const uint8_t> apdu) const;
    std::string HandleApduStatus(size_t channel, uint8_t apdu_class, uint8_t p1, uint8_t p2,
                                 uint8_t p3) const;
    std::string HandleApduManageChannel(uint8_t apdu_class, uint8_t p1, uint8_t p2, uint8_t p3);

    std::array<LogicalChannel, kMaxLogicalChannels> channels_;
    std::array<uint8_t, 32U> msisdn_record_;
    std::array<uint8_t, 32U> mbdn_record_;
    std::array<uint8_t, 15U> fplmn_bytes_;
    std::string pin_ = "0000";
    std::string puk_ = "12345678";
    std::string last_status_fcp_hex_;
    int pin_retries_ = 3;
    int puk_retries_ = 6;
    SimStatus status_ = SimStatus::kReady;
    bool carrier_restricted_ = false;
};

}  // namespace goldfish::legacy
