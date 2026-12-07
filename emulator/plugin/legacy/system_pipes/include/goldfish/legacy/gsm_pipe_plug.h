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

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

#include "goldfish/async/event_loop.h"
#include "goldfish/devices/connector_registry.h"
#include "goldfish/devices/internal/hal_plug.h"
#include "goldfish/legacy/at_framer.h"
#include "goldfish/legacy/legacy_modem.h"

namespace goldfish::legacy {

/**
 * @brief Bridges a guest `pipe:qemud:gsm` channel to an in-plugin `LegacyModem`.
 *
 * The radio HAL (`rild`) of an Android API 24-30 guest opens the goldfish pipe
 * service `pipe:qemud:gsm` and exchanges raw AT commands and responses on it
 * (despite the `qemud:` prefix, there is no 4-hex-digit length framing). This
 * plug frames incoming guest bytes with `AtFramer`, dispatches complete AT
 * lines and SMS PDUs to `LegacyModem`, and routes unsolicited modem output
 * back to the guest socket on `client_loop`.
 *
 * - Guest bytes received before `OnConnect()` are buffered up to
 *   `kMaxPendingToModemBytes` and flushed once connected.
 * - Registering a new plug replaces the active unsolicited sink on `modem_`,
 *   so when `rild` restarts or reconnects after a snapshot load, unsolicited
 *   events follow the new pipe seamlessly.
 *
 * @note Threading: `OnConnect()`, `OnReceive()`, and `OnClose()` must run on
 * `client_loop`, where `ConnectorRegistry` delivers them, and `DCHECK` it.
 * Unsolicited callbacks from `LegacyModem` hop onto `client_loop` via
 * `EventLoop::Post()` before writing to `Socket()`.
 */
class GsmPipePlug final : public devices::HalPlug,
                          public std::enable_shared_from_this<GsmPipePlug> {
  private:
    struct Private {};

  public:
    /** @brief Name of the service: guests reach it as `pipe:qemud:gsm`. */
    static constexpr std::string_view kServiceName = "gsm";

    /**
     * @brief Limit on guest bytes buffered before `OnConnect()` runs.
     *
     * A guest exceeding this cap before connection completes is disconnected.
     */
    static constexpr size_t kMaxPendingToModemBytes = size_t{64U} * 1024U;

    /**
     * @brief Creates a plug. May be called on any thread.
     *
     * @param client_loop Loop running `HalPlug` and unsolicited delivery
     *        callbacks; never null and must outlive the plug and any
     *        concurrent unsolicited delivery from @p modem.
     * @param modem Shared in-plugin `LegacyModem`; never null.
     * @return Newly created plug owned by a `std::shared_ptr`.
     */
    static std::shared_ptr<GsmPipePlug> Create(async::EventLoop* client_loop,
                                               std::shared_ptr<LegacyModem> modem);

    /** @brief Use `Create()`: the plug must be owned by a `shared_ptr`. */
    GsmPipePlug(Private, async::EventLoop* client_loop, std::shared_ptr<LegacyModem> modem);

    /** @brief Unregisters the unsolicited sink if still registered. */
    ~GsmPipePlug() override;

    GsmPipePlug(const GsmPipePlug&) = delete;
    GsmPipePlug& operator=(const GsmPipePlug&) = delete;

    /** @brief Registers the unsolicited sink and flushes buffered guest bytes. */
    void OnConnect() override;

    /**
     * @brief Frames incoming guest AT bytes into `LegacyModem` and writes replies.
     *
     * @param data Raw AT command bytes written by the guest RIL.
     */
    void OnReceive(std::string_view data) override;

    /** @brief Detaches from `LegacyModem` and discards buffered state. */
    void OnClose() override;

  private:
    void ProcessGuestBytes(std::string_view data);
    void SendToGuest(std::string_view data);

    async::EventLoop* const client_loop_;       ///< Runs all socket I/O for this plug.
    const std::shared_ptr<LegacyModem> modem_;  ///< In-plugin legacy AT modem backend.
    AtFramer framer_;                           ///< Per-connection AT line / SMS PDU framer.
    std::string pending_to_modem_;              ///< Guest bytes received before `OnConnect()`.
    uint64_t sink_id_ = 0U;                     ///< Active unsolicited sink handle on `modem_`.
    bool guest_connected_ = false;  ///< True after `OnConnect()` and before `OnClose()`.
    bool closed_ = false;           ///< Terminal flag stopping further I/O.
};

/**
 * @brief Registers the `pipe:qemud:gsm` service for API 24-30 guests.
 *
 * The registered factory runs on the QEMU thread with the BQL held and only
 * allocates `GsmPipePlug`; all modem I/O and unsolicited delivery run on
 * `client_loop`.
 *
 * @param registry Connector registry queried by `goldfish_pipe`; never null.
 * @param client_loop Loop executing `HalPlug` callbacks; must outlive the registry.
 * @param qemu_loop QEMU main loop performing guest pipe I/O; never null.
 * @param modem Shared `LegacyModem` backing all guest GSM pipe sessions; never null.
 */
void RegisterGsmPipeService(devices::IConnectorRegistry* registry, async::EventLoop* client_loop,
                            async::EventLoop* qemu_loop, std::shared_ptr<LegacyModem> modem);

}  // namespace goldfish::legacy
