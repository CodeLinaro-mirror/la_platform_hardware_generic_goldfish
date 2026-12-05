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

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

#include "absl/base/thread_annotations.h"
#include "absl/container/flat_hash_set.h"
#include "absl/hash/hash.h"
#include "absl/synchronization/mutex.h"

#include "goldfish/eventing/event_sources.h"
#include "goldfish/eventing/observable_value.h"
#include "vehicle_service.pb.h"

namespace goldfish::avd_universe::vehicle {

/// Protobuf representation of a single VHAL property value shared with `VehicleService`.
using ::android::emulation::control::incubating::VehiclePropValue;

/// Observable event source that notifies listeners on every property update.
using ObservableVehiclePropValue =
        eventing::ObservableValue<VehiclePropValue, eventing::ObservableValueTriggerAlways>;

/**
 * @brief Shared AVD universe channel bridging `pipe:qemud:car` with `VehicleService` and
 * `CarService`.
 *
 * @details Thread-safe. Outbound sends serialize `OutboundMessages()` notifications and socket
 * dispatch under `send_mutex_` so observer order matches wire order. Lock hierarchy:
 * `connection_mutex_` -> `send_mutex_` -> `state_mutex_` (`guest_state_mutex_` is an independent
 * leaf lock).
 */
class VehicleChannel {
  public:
    /// Opaque token identifying a single attached `pipe:qemud:car` guest session.
    struct ConnectionToken {
        uint64_t value = 0;  ///< Unique session identifier (`0` means no active connection).

        /// Compares two connection tokens for equality.
        bool operator==(const ConnectionToken&) const = default;
    };

    /// Callback that frames and writes a serialized `vhal_proto::EmulatorMessage` to the guest.
    using Sender = std::function<void(std::string_view payload)>;

    /// Sentinel token representing no active guest connection.
    static constexpr ConnectionToken kInvalidConnectionToken{0};

    /// Maximum serialized outbound payload size in bytes (guest `PipeComm::read()` uses a fixed
    /// 2048-byte `MAX_RX_MSG_SZ` buffer and terminates `readThread()` when `size >= 2048`).
    static constexpr size_t kMaxOutboundPayloadBytes = 2047U;

    /// Origin category for serialized host-to-guest VHAL messages.
    enum class SendOrigin {
        kClient,    ///< Explicit client request (e.g. `CarService.sendCarEvent`).
        kInternal,  ///< Internal host request (e.g. boot probe or initial snapshot query).
    };

    /// Synchronous event fired immediately before an accepted outbound message hits the guest pipe.
    struct OutboundMessage {
        std::string_view payload;  ///< Serialized `EmulatorMessage`; valid only during callback.
        SendOrigin origin;         ///< Origin classification of the outbound message.
    };

    /// Returns the typed host-to-guest property stream.
    ObservableVehiclePropValue& HostToGuest() { return host_to_guest_; }

    /// Returns the typed guest-to-host property stream.
    ObservableVehiclePropValue& GuestToHost() { return guest_to_host_; }

    /// Returns the event source for inbound serialized `EmulatorMessage` frames from the guest.
    android::base::eventing::CallbackEventSource<std::string>& GuestMessages() {
        return guest_messages_;
    }

    /// Returns the event source for accepted outbound serialized `EmulatorMessage` frames, fired
    /// under `send_mutex_`.
    android::base::eventing::CallbackEventSource<OutboundMessage>& OutboundMessages() {
        return outbound_messages_;
    }

    /// Returns the event source for connection state transitions (`true` = connected, `false` =
    /// disconnected).
    android::base::eventing::CallbackEventSource<bool>& GuestConnected() {
        return guest_connected_;
    }

    /**
     * @brief Stores or updates the cached guest property value keyed by `(prop(), area_id())`.
     *
     * @param prop_value Latest typed property value to record.
     */
    void SetGuestState(VehiclePropValue prop_value) ABSL_LOCKS_EXCLUDED(guest_state_mutex_);

    /**
     * @brief Looks up the latest cached guest property value for `(prop_id, area_id)`.
     *
     * @param prop_id VHAL property identifier.
     * @param area_id VHAL area identifier.
     * @return Copy of the cached property value, or `std::nullopt` if absent.
     */
    std::optional<VehiclePropValue> GetGuestState(int32_t prop_id, int32_t area_id) const
            ABSL_LOCKS_EXCLUDED(guest_state_mutex_);

    /**
     * @brief Attaches a sender for a connected `pipe:qemud:car` session.
     *
     * @details If an older session is still attached, notifies `GuestConnected()` with `false`
     * before installing the new sender and notifying `true`.
     *
     * @param sender Non-empty callback transmitting serialized payloads to the guest socket.
     * @return Unique non-zero token, or `kInvalidConnectionToken` if `sender` is empty.
     */
    ConnectionToken AttachSender(Sender sender)
            ABSL_LOCKS_EXCLUDED(connection_mutex_, send_mutex_, state_mutex_);

    /**
     * @brief Detaches the active sender if it still matches `token` and notifies `false`.
     *
     * @param token Token returned by the matching `AttachSender()` call.
     */
    void DetachSender(ConnectionToken token)
            ABSL_LOCKS_EXCLUDED(connection_mutex_, send_mutex_, state_mutex_);

    /**
     * @brief Returns whether a guest `pipe:qemud:car` sender is currently attached.
     *
     * @return `true` if connected; `false` otherwise.
     */
    bool IsGuestConnected() const ABSL_LOCKS_EXCLUDED(state_mutex_);

    /**
     * @brief Returns whether `token` is valid and matches the currently active connection.
     *
     * @param token Connection token to check.
     * @return `true` if `token` is active; `false` otherwise.
     */
    bool IsActiveConnection(ConnectionToken token) const ABSL_LOCKS_EXCLUDED(state_mutex_);

    /**
     * @brief Sends a serialized `EmulatorMessage` payload to the active guest connection.
     *
     * @param payload Serialized protobuf bytes to transmit.
     * @param origin Origin classification emitted on `OutboundMessages()`.
     * @return `true` if an active sender dispatched the payload; `false` if disconnected or if
     * `payload` exceeds `kMaxOutboundPayloadBytes`.
     */
    bool SendToGuest(std::string_view payload, SendOrigin origin)
            ABSL_LOCKS_EXCLUDED(send_mutex_, state_mutex_);

    /**
     * @brief Sends a serialized `EmulatorMessage` payload only if `token` is still active.
     *
     * @param token Connection token that must match the currently active session.
     * @param payload Serialized protobuf bytes to transmit.
     * @param origin Origin classification emitted on `OutboundMessages()`.
     * @return `true` if `token` matched and the payload was dispatched; `false` if disconnected,
     * mismatched, or `payload` exceeds `kMaxOutboundPayloadBytes`.
     */
    bool SendToGuestForToken(ConnectionToken token, std::string_view payload, SendOrigin origin)
            ABSL_LOCKS_EXCLUDED(send_mutex_, state_mutex_);

  private:
    struct PropKey {
        int32_t prop_id;
        int32_t area_id;
    };

    struct VehiclePropValueHash {
        using is_transparent = void;

        size_t operator()(const VehiclePropValue& value) const {
            return absl::HashOf(value.prop(), value.area_id());
        }
        size_t operator()(PropKey key) const { return absl::HashOf(key.prop_id, key.area_id); }
    };

    struct VehiclePropValueEq {
        using is_transparent = void;

        bool operator()(const VehiclePropValue& lhs, const VehiclePropValue& rhs) const {
            return lhs.prop() == rhs.prop() && lhs.area_id() == rhs.area_id();
        }
        bool operator()(const VehiclePropValue& lhs, PropKey rhs) const {
            return lhs.prop() == rhs.prop_id && lhs.area_id() == rhs.area_id;
        }
        bool operator()(PropKey lhs, const VehiclePropValue& rhs) const {
            return lhs.prop_id == rhs.prop() && lhs.area_id == rhs.area_id();
        }
    };

    bool SendImpl(std::optional<ConnectionToken> required_token, std::string_view payload,
                  SendOrigin origin) ABSL_LOCKS_EXCLUDED(send_mutex_, state_mutex_);

    ObservableVehiclePropValue host_to_guest_;
    ObservableVehiclePropValue guest_to_host_;
    absl::flat_hash_set<VehiclePropValue, VehiclePropValueHash, VehiclePropValueEq> guest_state_
            ABSL_GUARDED_BY(guest_state_mutex_);
    android::base::eventing::CallbackEventSource<std::string> guest_messages_;
    android::base::eventing::CallbackEventSource<OutboundMessage> outbound_messages_;
    android::base::eventing::CallbackEventSource<bool> guest_connected_;
    Sender active_sender_ ABSL_GUARDED_BY(state_mutex_);
    ConnectionToken next_token_ ABSL_GUARDED_BY(state_mutex_) = kInvalidConnectionToken;
    ConnectionToken active_token_ ABSL_GUARDED_BY(state_mutex_) = kInvalidConnectionToken;

    // Independent leaf lock guarding `guest_state_`; never nested with the locks below.
    mutable absl::Mutex guest_state_mutex_;
    // Serializes `AttachSender()` / `DetachSender()` and their `guest_connected_` notifications so
    // observers see transitions in order without holding `send_mutex_` or `state_mutex_` (callbacks
    // may call `IsGuestConnected()` / `SendToGuest()`).
    absl::Mutex connection_mutex_ ABSL_ACQUIRED_BEFORE(send_mutex_, state_mutex_);
    // Serializes `outbound_messages_` notifications with `sender(payload)` dispatch so observer
    // order matches wire order, and drains any in-flight send before `AttachSender()` /
    // `DetachSender()` clears a session and fires `guest_connected_(false)`.
    absl::Mutex send_mutex_ ABSL_ACQUIRED_AFTER(connection_mutex_)
            ABSL_ACQUIRED_BEFORE(state_mutex_);
    // Guards connection state above for short, non-I/O reads (`IsGuestConnected()` /
    // `IsActiveConnection()`) without blocking on in-flight sends or connection notifications.
    mutable absl::Mutex state_mutex_ ABSL_ACQUIRED_AFTER(connection_mutex_, send_mutex_);
};

}  // namespace goldfish::avd_universe::vehicle
