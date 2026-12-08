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

#include <grpcpp/grpcpp.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <string_view>

#include "absl/base/thread_annotations.h"
#include "absl/synchronization/mutex.h"
#include "google/protobuf/empty.pb.h"

#include "car_service.grpc.pb.h"
#include "car_service.pb.h"
#include "goldfish/avd_universe/vehicle/vehicle_data.h"
#include "goldfish/eventing/event_sources.h"

namespace android::emulation::control::incubating {

/// Callback-enabled gRPC base type for `android.emulation.control.incubating.CarService`.
using CarServiceBase = CarService::WithCallbackMethod_sendCarEvents<
        CarService::WithCallbackMethod_receiveCarEvents<CarService::Service>>;

/**
 * @brief Incubating gRPC implementation of `CarService` backed by `VehicleChannel` (b/586611106).
 *
 * @details Every new `receiveCarEvents` subscriber receives the current VHAL property configs
 * (`GET_CONFIG_ALL_RESP`) and property values (`GET_PROPERTY_ALL_RESP`) strictly before any
 * subsequent incremental VHAL updates, without disturbing already-initialized subscribers.
 *
 * ### Lifetime & Threading
 * - All RPC methods are thread-safe.
 * - `channel` must outlive this instance, and the gRPC server must shut down before destruction.
 */
class CarServiceImpl final : public CarServiceBase {
  public:
    /// Maximum outbound `CarEvent.data` size, matching `VehicleChannel::kMaxOutboundPayloadBytes`.
    static constexpr size_t kMaxOutboundFrameBytes =
            ::goldfish::avd_universe::vehicle::VehicleChannel::kMaxOutboundPayloadBytes;
    /// Maximum inbound guest message size accepted before protobuf parsing (8 MiB).
    static constexpr size_t kMaxInboundMessageBytes = size_t{8} * 1024U * 1024U;
    /// Maximum concurrent `receiveCarEvents` streams.
    static constexpr size_t kMaxSubscribers = 64;
    /// Maximum pre-snapshot frames buffered per uninitialized stream.
    static constexpr size_t kMaxBufferedPreInitEvents = 512;
    /// Maximum pre-snapshot payload bytes buffered per uninitialized stream (8 MiB).
    static constexpr size_t kMaxBufferedPreInitBytes = size_t{8} * 1024U * 1024U;
    /// Maximum pending gRPC writes per stream before finishing with `RESOURCE_EXHAUSTED`.
    static constexpr size_t kMaxPendingWrites = 1024;
    /// Maximum pending gRPC write bytes per stream (24 MiB).
    static constexpr size_t kMaxPendingWriteBytes = size_t{24} * 1024U * 1024U;

    /**
     * @brief Constructs the service and subscribes to `channel` events.
     *
     * @param channel Shared AVD universe vehicle channel; must outlive this object.
     */
    explicit CarServiceImpl(::goldfish::avd_universe::vehicle::VehicleChannel& channel);

    /// Unregisters all `VehicleChannel` callbacks.
    ~CarServiceImpl() override;

    CarServiceImpl(const CarServiceImpl&) = delete;
    CarServiceImpl& operator=(const CarServiceImpl&) = delete;

    /**
     * @brief Sends a single serialized VHAL `EmulatorMessage` payload to the guest.
     *
     * @param context gRPC server context (unused).
     * @param request Outbound `CarEvent`; `data` must be `1..kMaxOutboundFrameBytes` bytes.
     * @param response Empty response message (unused).
     * @return `OK` when valid, or `INVALID_ARGUMENT` if `request` is null or size is out of range.
     */
    ::grpc::Status sendCarEvent(::grpc::ServerContext* context, const CarEvent* request,
                                ::google::protobuf::Empty* response) override;

    /**
     * @brief Streams serialized VHAL `EmulatorMessage` payloads from the client to the guest.
     *
     * @param context gRPC callback server context (unused).
     * @param response Empty response message (unused).
     * @return Self-deleting server read reactor; finishes with `INVALID_ARGUMENT` on invalid size.
     */
    ::grpc::ServerReadReactor<CarEvent>* sendCarEvents(
            ::grpc::CallbackServerContext* context, ::google::protobuf::Empty* response) override;

    /**
     * @brief Streams VHAL `EmulatorMessage` events, starting with `GET_CONFIG_ALL_RESP` and
     * `GET_PROPERTY_ALL_RESP`.
     *
     * @param context gRPC callback server context (unused).
     * @param request Empty request message (unused).
     * @return Self-deleting server write reactor; finishes with `RESOURCE_EXHAUSTED` when
     * `kMaxSubscribers` is reached.
     */
    ::grpc::ServerWriteReactor<CarEvent>* receiveCarEvents(
            ::grpc::CallbackServerContext* context,
            const ::google::protobuf::Empty* request) override;

    /**
     * @brief Returns the current number of uninitialized `receiveCarEvents` subscribers.
     *
     * @details Intended for deterministic test synchronization when verifying pre-boot stream
     * setup and teardown without fixed sleeps.
     *
     * @return Count of active streams that have not yet emitted an initial snapshot.
     */
    size_t UninitializedSubscriberCountForTesting() const {
        return uninitialized_subscribers_.load(std::memory_order_acquire);
    }

  private:
    class CarEventWriter;

    struct PendingPropertyOrigin {
        bool is_client = false;
        uint64_t seq = 0;
    };

    struct StreamEvent {
        enum class Kind {
            kDisconnected,
            kConfigAllResp,
            kPropertyAllResp,
            kAsyncUpdate,
            kOther,
        };

        std::shared_ptr<const std::string> payload;
        uint64_t property_seq = 0;
        Kind kind = Kind::kOther;
        bool deliver_to_initialized = true;
        bool parsed_ok = true;
        bool snapshot_ok = true;
    };

    using StreamEventSource = ::android::base::eventing::CallbackEventSource<StreamEvent>;
    using CallbackId = StreamEventSource::CallbackId;

    ::grpc::Status DispatchClientEvent(std::string_view payload);
    void RequestSnapshotIfConnected();
    void OnOutboundMessage(
            const ::goldfish::avd_universe::vehicle::VehicleChannel::OutboundMessage& msg)
            ABSL_LOCKS_EXCLUDED(origin_mutex_);
    void OnGuestConnected(bool connected) ABSL_LOCKS_EXCLUDED(origin_mutex_);
    void OnGuestMessage(const std::string& raw) ABSL_LOCKS_EXCLUDED(origin_mutex_);

    ::goldfish::avd_universe::vehicle::VehicleChannel& channel_;
    StreamEventSource stream_events_;
    std::deque<bool> pending_config_is_client_ ABSL_GUARDED_BY(origin_mutex_);
    std::deque<PendingPropertyOrigin> pending_property_origins_ ABSL_GUARDED_BY(origin_mutex_);
    uint64_t next_property_seq_ ABSL_GUARDED_BY(origin_mutex_) = 0;
    std::atomic<size_t> active_subscribers_{0};
    std::atomic<size_t> uninitialized_subscribers_{0};
    CallbackId guest_msg_cb_id_ = StreamEventSource::kInvalidCallbackId;
    CallbackId outbound_cb_id_ = StreamEventSource::kInvalidCallbackId;
    CallbackId guest_conn_cb_id_ = StreamEventSource::kInvalidCallbackId;
    absl::Mutex origin_mutex_;
};

}  // namespace android::emulation::control::incubating
