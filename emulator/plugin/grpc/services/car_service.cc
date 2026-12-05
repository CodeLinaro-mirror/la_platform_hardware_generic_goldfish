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

#include "android/emulation/control/incubating/car_service.h"

#include <grpcpp/grpcpp.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/base/thread_annotations.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/log/log.h"
#include "absl/strings/str_format.h"
#include "absl/synchronization/mutex.h"
#include "google/protobuf/util/message_differencer.h"

#include "android/emulation/control/grpc_event_stream_support.h"
#include "android/emulation/control/simple_async_grpc.h"
#include "goldfish/avd_universe/vehicle/vehicle_data.h"

// Prevent Windows macro collisions with enum values in VehicleHalProto.proto.
#ifdef ERROR
#undef ERROR
#endif
#ifdef ERROR_INVALID_OPERATION
#undef ERROR_INVALID_OPERATION
#endif
#include "VehicleHalProto.pb.h"

namespace android::emulation::control::incubating {
namespace {

using ::goldfish::avd_universe::vehicle::VehicleChannel;
using ::google::protobuf::util::MessageDifferencer;
using PropKey = std::pair<int32_t, int32_t>;
using PayloadPtr = std::shared_ptr<const std::string>;

constexpr size_t kMaxPendingOrigins = 256;

static_assert(CarServiceImpl::kMaxInboundMessageBytes <=
                      static_cast<size_t>(std::numeric_limits<int>::max()),
              "kMaxInboundMessageBytes must fit in protobuf ParseFromArray int");
static_assert(CarServiceImpl::kMaxInboundMessageBytes * 2U +
                              CarServiceImpl::kMaxBufferedPreInitBytes <=
                      CarServiceImpl::kMaxPendingWriteBytes,
              "Snapshot plus pre-init buffer must fit within kMaxPendingWriteBytes");
static_assert(2U + CarServiceImpl::kMaxBufferedPreInitEvents <= CarServiceImpl::kMaxPendingWrites,
              "Snapshot plus pre-init buffer must fit within kMaxPendingWrites");

PropKey MakePropKey(const vhal_proto::VehiclePropValue& val) {
    return {val.prop(), val.has_area_id() ? val.area_id() : 0};
}

bool IsValueCoveredBySnapshot(const vhal_proto::VehiclePropValue& async_val,
                              const vhal_proto::VehiclePropValue& snap_val) {
    if (async_val.has_timestamp() && async_val.timestamp() > 0 && snap_val.has_timestamp() &&
        snap_val.timestamp() > 0) {
        if (async_val.timestamp() > snap_val.timestamp()) {
            return false;
        }
        if (snap_val.timestamp() > async_val.timestamp()) {
            return true;
        }
    }
    return MessageDifferencer::Equals(async_val, snap_val);
}

bool ShouldDropPreSnapshotAsync(
        const std::string& raw_async,
        const absl::flat_hash_map<PropKey, const vhal_proto::VehiclePropValue*>& snap_map,
        absl::flat_hash_set<PropKey>* kept_keys) {
    vhal_proto::EmulatorMessage msg;
    if (!msg.ParseFromArray(raw_async.data(), static_cast<int>(raw_async.size())) ||
        msg.value_size() == 0) {
        return false;
    }
    bool all_covered = true;
    for (int i = 0; i < msg.value_size(); ++i) {
        const auto& val = msg.value(i);
        const PropKey key = MakePropKey(val);
        if (kept_keys->contains(key)) {
            all_covered = false;
            break;
        }
        const auto it = snap_map.find(key);
        if (it == snap_map.end() || !IsValueCoveredBySnapshot(val, *it->second)) {
            all_covered = false;
            break;
        }
    }
    if (all_covered) {
        return true;
    }
    for (int i = 0; i < msg.value_size(); ++i) {
        kept_keys->insert(MakePropKey(msg.value(i)));
    }
    return false;
}

std::string SerializeCommand(vhal_proto::MsgType msg_type) {
    vhal_proto::EmulatorMessage cmd;
    cmd.set_msg_type(msg_type);
    cmd.set_status(vhal_proto::RESULT_OK);
    std::string out;
    if (!cmd.SerializeToString(&out)) {
        LOG(ERROR) << "Failed to serialize VHAL command " << msg_type;
    }
    return out;
}

}  // namespace

class CarServiceImpl::CarEventWriter final
        : public ::android::emulation::control::BaseEventStreamWriter<CarEvent, StreamEvent> {
  public:
    CarEventWriter(CarServiceImpl* service, StreamEventSource* source)
            : BaseEventStreamWriter(source), service_(service) {
        service_->uninitialized_subscribers_.fetch_add(1U, std::memory_order_acq_rel);
        Subscribe();
        {
            const absl::MutexLock state_lock(&state_mutex_);
            const absl::MutexLock origin_lock(&service_->origin_mutex_);
            min_property_seq_ = service_->next_property_seq_ + 1U;
        }
        service_->RequestSnapshotIfConnected();
    }

    ~CarEventWriter() override {
        Unsubscribe();
        MarkInitializedOnce();
        service_->active_subscribers_.fetch_sub(1U, std::memory_order_acq_rel);
    }

    void OnWriteDone(bool ok) override {
        {
            const absl::MutexLock lock(&state_mutex_);
            if (!pending_sizes_.empty()) {
                const size_t completed = pending_sizes_.front();
                pending_sizes_.pop_front();
                pending_bytes_ = (pending_bytes_ >= completed) ? (pending_bytes_ - completed) : 0;
            }
        }
        BaseEventStreamWriter::OnWriteDone(ok);
    }

    void EventArrived(const StreamEvent& ev) override {
        bool became_initialized = false;
        bool overflowed_now = false;
        {
            const absl::MutexLock write_lock(&write_serialize_mutex_);
            std::vector<PayloadPtr> to_write;
            {
                const absl::MutexLock lock(&state_mutex_);
                if (overflowed_) {
                    return;
                }
                if (ev.kind == StreamEvent::Kind::kDisconnected) {
                    if (!initialized_) {
                        config_resp_.reset();
                        property_resp_.reset();
                        buffered_.clear();
                        buffered_bytes_ = 0;
                        min_property_seq_ = std::max(min_property_seq_, ev.property_seq);
                    }
                    return;
                }
                if (!ev.payload) {
                    return;
                }
                if (initialized_) {
                    if (ev.deliver_to_initialized) {
                        to_write.push_back(ev.payload);
                    }
                } else {
                    HandlePreInitLocked(ev, &to_write, &became_initialized);
                }
            }
            overflowed_now = WritePayloadsLocked(to_write);
        }
        if (became_initialized) {
            MarkInitializedOnce();
        }
        if (overflowed_now) {
            // SetFinished() already ran under write_serialize_mutex_ so OnWriteDone() cannot start
            // another write before Finish(). Call ServerWriteReactor::Finish directly outside locks
            // so we never invoke RemoveCallback() re-entrantly or hold a mutex across Finish().
            ::grpc::ServerWriteReactor<CarEvent>::Finish(::grpc::Status(
                    ::grpc::StatusCode::RESOURCE_EXHAUSTED,
                    absl::StrFormat("CarService receiveCarEvents client write queue limit exceeded "
                                    "(max %zu pending writes or %zu bytes). Drain incoming events "
                                    "faster and resubscribe.",
                                    kMaxPendingWrites, kMaxPendingWriteBytes)));
        }
    }

  private:
    struct BufferedEvent {
        PayloadPtr payload;
        bool pre_snapshot_async = false;
    };

    void HandlePreInitLocked(const StreamEvent& ev, std::vector<PayloadPtr>* to_write,
                             bool* became_initialized) ABSL_EXCLUSIVE_LOCKS_REQUIRED(state_mutex_) {
        if (!ev.parsed_ok) {
            return;
        }
        switch (ev.kind) {
        case StreamEvent::Kind::kConfigAllResp:
            if (!config_resp_) {
                config_resp_ = ev.payload;
                TryCompleteSnapshotLocked(to_write, became_initialized);
            } else if (ev.deliver_to_initialized) {
                BufferLocked(ev.payload, /*pre_snapshot_async=*/false);
            }
            break;
        case StreamEvent::Kind::kPropertyAllResp:
            if (property_resp_) {
                if (ev.deliver_to_initialized) {
                    BufferLocked(ev.payload, /*pre_snapshot_async=*/false);
                }
                break;
            }
            if (ev.property_seq > 0 && ev.property_seq < min_property_seq_) {
                break;
            }
            property_resp_ = ev.payload;
            if (ev.snapshot_ok && !buffered_.empty()) {
                DropStaleBufferedAsyncLocked(*ev.payload);
            }
            TryCompleteSnapshotLocked(to_write, became_initialized);
            break;
        case StreamEvent::Kind::kAsyncUpdate:
            BufferLocked(ev.payload, /*pre_snapshot_async=*/!property_resp_);
            break;
        case StreamEvent::Kind::kOther:
        case StreamEvent::Kind::kDisconnected:
        default:
            BufferLocked(ev.payload, /*pre_snapshot_async=*/false);
            break;
        }
    }

    void BufferLocked(const PayloadPtr& payload, bool pre_snapshot_async)
            ABSL_EXCLUSIVE_LOCKS_REQUIRED(state_mutex_) {
        const size_t payload_bytes = payload->size();
        if (payload_bytes > kMaxBufferedPreInitBytes) {
            if (!logged_pre_init_drop_) {
                logged_pre_init_drop_ = true;
                LOG(WARNING) << "CarService pre-init event (" << payload_bytes
                             << " bytes) exceeds pre-init buffer budget ("
                             << kMaxBufferedPreInitBytes << " bytes); dropping event.";
            }
            return;
        }
        while (!buffered_.empty() && (buffered_.size() >= kMaxBufferedPreInitEvents ||
                                      payload_bytes > kMaxBufferedPreInitBytes - buffered_bytes_)) {
            const size_t dropped_bytes = buffered_.front().payload->size();
            buffered_bytes_ =
                    (buffered_bytes_ >= dropped_bytes) ? (buffered_bytes_ - dropped_bytes) : 0;
            buffered_.pop_front();
            if (!logged_pre_init_drop_) {
                logged_pre_init_drop_ = true;
                LOG(WARNING) << "CarService pre-init buffer exceeded limit ("
                             << kMaxBufferedPreInitEvents << " events / "
                             << kMaxBufferedPreInitBytes
                             << " bytes); dropping oldest buffered event.";
            }
        }
        buffered_.push_back({payload, pre_snapshot_async});
        buffered_bytes_ += payload_bytes;
    }

    void DropStaleBufferedAsyncLocked(const std::string& raw_snapshot)
            ABSL_EXCLUSIVE_LOCKS_REQUIRED(state_mutex_) {
        vhal_proto::EmulatorMessage snap;
        if (!snap.ParseFromArray(raw_snapshot.data(), static_cast<int>(raw_snapshot.size()))) {
            return;
        }
        absl::flat_hash_map<PropKey, const vhal_proto::VehiclePropValue*> snap_map;
        snap_map.reserve(static_cast<size_t>(snap.value_size()));
        for (int i = 0; i < snap.value_size(); ++i) {
            const auto& val = snap.value(i);
            snap_map[MakePropKey(val)] = &val;
        }
        std::deque<BufferedEvent> kept;
        absl::flat_hash_set<PropKey> kept_keys;
        size_t kept_bytes = 0;
        for (auto& entry : buffered_) {
            if (entry.pre_snapshot_async && entry.payload &&
                ShouldDropPreSnapshotAsync(*entry.payload, snap_map, &kept_keys)) {
                continue;
            }
            entry.pre_snapshot_async = false;
            if (entry.payload) {
                kept_bytes += entry.payload->size();
            }
            kept.push_back(std::move(entry));
        }
        buffered_ = std::move(kept);
        buffered_bytes_ = kept_bytes;
    }

    void TryCompleteSnapshotLocked(std::vector<PayloadPtr>* to_write, bool* became_initialized)
            ABSL_EXCLUSIVE_LOCKS_REQUIRED(state_mutex_) {
        if (!config_resp_ || !property_resp_) {
            return;
        }
        to_write->reserve(2U + buffered_.size());
        to_write->push_back(std::move(config_resp_));
        to_write->push_back(std::move(property_resp_));
        for (auto& entry : buffered_) {
            to_write->push_back(std::move(entry.payload));
        }
        buffered_.clear();
        buffered_bytes_ = 0;
        initialized_ = true;
        *became_initialized = true;
    }

    bool WritePayloadsLocked(const std::vector<PayloadPtr>& payloads)
            ABSL_EXCLUSIVE_LOCKS_REQUIRED(write_serialize_mutex_)
                    ABSL_LOCKS_EXCLUDED(state_mutex_) {
        for (const auto& payload : payloads) {
            if (!payload || IsFinished() || IsCancelled()) {
                return false;
            }
            const size_t bytes = payload->size();
            bool overflowed_now = false;
            {
                const absl::MutexLock lock(&state_mutex_);
                if (overflowed_) {
                    return false;
                }
                if (pending_sizes_.size() >= kMaxPendingWrites ||
                    bytes > kMaxPendingWriteBytes - pending_bytes_) {
                    overflowed_ = true;
                    overflowed_now = true;
                    LOG(WARNING) << "Closing stalled CarService stream (pending "
                                 << pending_sizes_.size() << " msgs / " << pending_bytes_
                                 << " bytes, incoming " << bytes << " bytes).";
                } else {
                    pending_sizes_.push_back(bytes);
                    pending_bytes_ += bytes;
                }
            }
            if (overflowed_now) {
                return SetFinished();
            }
            CarEvent event;
            event.set_data(payload->data(), payload->size());
            Write(std::move(event));
        }
        return false;
    }

    void MarkInitializedOnce() {
        if (!counted_initialized_.exchange(true, std::memory_order_acq_rel)) {
            service_->uninitialized_subscribers_.fetch_sub(1U, std::memory_order_acq_rel);
        }
    }

    std::deque<BufferedEvent> buffered_ ABSL_GUARDED_BY(state_mutex_);
    std::deque<size_t> pending_sizes_ ABSL_GUARDED_BY(state_mutex_);
    PayloadPtr config_resp_ ABSL_GUARDED_BY(state_mutex_);
    PayloadPtr property_resp_ ABSL_GUARDED_BY(state_mutex_);
    CarServiceImpl* const service_;
    uint64_t min_property_seq_ ABSL_GUARDED_BY(state_mutex_) = std::numeric_limits<uint64_t>::max();
    size_t buffered_bytes_ ABSL_GUARDED_BY(state_mutex_) = 0;
    size_t pending_bytes_ ABSL_GUARDED_BY(state_mutex_) = 0;
    std::atomic<bool> counted_initialized_{false};
    bool initialized_ ABSL_GUARDED_BY(state_mutex_) = false;
    bool overflowed_ ABSL_GUARDED_BY(state_mutex_) = false;
    bool logged_pre_init_drop_ ABSL_GUARDED_BY(state_mutex_) = false;

    // Serializes EventArrived() state transitions and gRPC Write() enqueue order so
    // pending_sizes_ stays aligned with write_queue_ and snapshots precede incremental updates
    // (never acquired in OnWriteDone()).
    absl::Mutex write_serialize_mutex_ ABSL_ACQUIRED_BEFORE(state_mutex_);
    // Also acquired before CarServiceImpl::origin_mutex_.
    mutable absl::Mutex state_mutex_ ABSL_ACQUIRED_AFTER(write_serialize_mutex_);
};

CarServiceImpl::CarServiceImpl(VehicleChannel& channel) : channel_(channel) {
    guest_msg_cb_id_ = channel_.GuestMessages().AddCallback(
            [this](const std::string& raw) { OnGuestMessage(raw); });
    outbound_cb_id_ = channel_.OutboundMessages().AddCallback(
            [this](const VehicleChannel::OutboundMessage& msg) { OnOutboundMessage(msg); });
    guest_conn_cb_id_ = channel_.GuestConnected().AddCallback(
            [this](const bool connected) { OnGuestConnected(connected); });
}

CarServiceImpl::~CarServiceImpl() {
    channel_.GuestConnected().RemoveCallback(guest_conn_cb_id_);
    channel_.OutboundMessages().RemoveCallback(outbound_cb_id_);
    channel_.GuestMessages().RemoveCallback(guest_msg_cb_id_);
}

::grpc::Status CarServiceImpl::sendCarEvent(::grpc::ServerContext* /*context*/,
                                            const CarEvent* request,
                                            ::google::protobuf::Empty* /*response*/) {
    if (request == nullptr) {
        return ::grpc::Status(::grpc::StatusCode::INVALID_ARGUMENT,
                              "CarEvent request must not be null");
    }
    return DispatchClientEvent(request->data());
}

::grpc::ServerReadReactor<CarEvent>* CarServiceImpl::sendCarEvents(
        ::grpc::CallbackServerContext* /*context*/, ::google::protobuf::Empty* /*response*/) {
    return new ::SimpleServerLambdaReader<CarEvent>(
            [this](const CarEvent* request) -> ::grpc::Status {
                if (request == nullptr) {
                    return ::grpc::Status(::grpc::StatusCode::INVALID_ARGUMENT,
                                          "CarEvent request must not be null");
                }
                return DispatchClientEvent(request->data());
            });
}

::grpc::ServerWriteReactor<CarEvent>* CarServiceImpl::receiveCarEvents(
        ::grpc::CallbackServerContext* /*context*/, const ::google::protobuf::Empty* /*request*/) {
    const size_t previous = active_subscribers_.fetch_add(1U, std::memory_order_acq_rel);
    if (previous >= kMaxSubscribers) {
        active_subscribers_.fetch_sub(1U, std::memory_order_acq_rel);
        return new ::ErrorServerWriter<CarEvent>(::grpc::Status(
                ::grpc::StatusCode::RESOURCE_EXHAUSTED,
                absl::StrFormat("Too many concurrent CarService event subscribers (max %zu). "
                                "Close another receiveCarEvents stream and retry.",
                                kMaxSubscribers)));
    }
    return new CarEventWriter(this, &stream_events_);
}

::grpc::Status CarServiceImpl::DispatchClientEvent(std::string_view payload) {
    if (payload.empty()) {
        return ::grpc::Status(
                ::grpc::StatusCode::INVALID_ARGUMENT,
                absl::StrFormat("Failed to send CarEvent: payload is empty (0 bytes); expected "
                                "1..%zu bytes. Provide a non-empty serialized EmulatorMessage.",
                                kMaxOutboundFrameBytes));
    }
    if (payload.size() > kMaxOutboundFrameBytes) {
        return ::grpc::Status(
                ::grpc::StatusCode::INVALID_ARGUMENT,
                absl::StrFormat("Failed to send CarEvent: payload size %zu bytes exceeds maximum "
                                "%zu bytes (valid range 1..%zu bytes). Reduce the serialized "
                                "EmulatorMessage size.",
                                payload.size(), kMaxOutboundFrameBytes, kMaxOutboundFrameBytes));
    }
    channel_.SendToGuest(payload, VehicleChannel::SendOrigin::kClient);
    return ::grpc::Status::OK;
}

void CarServiceImpl::RequestSnapshotIfConnected() {
    if (!channel_.IsGuestConnected()) {
        return;
    }
    const std::string cfg_cmd = SerializeCommand(vhal_proto::GET_CONFIG_ALL_CMD);
    if (!cfg_cmd.empty()) {
        channel_.SendToGuest(cfg_cmd, VehicleChannel::SendOrigin::kInternal);
    }
    const std::string prop_cmd = SerializeCommand(vhal_proto::GET_PROPERTY_ALL_CMD);
    if (!prop_cmd.empty()) {
        channel_.SendToGuest(prop_cmd, VehicleChannel::SendOrigin::kInternal);
    }
}

void CarServiceImpl::OnOutboundMessage(const VehicleChannel::OutboundMessage& msg) {
    if (msg.payload.size() > static_cast<size_t>(std::numeric_limits<int>::max())) {
        return;
    }
    vhal_proto::EmulatorMessage parsed;
    if (!parsed.ParseFromArray(msg.payload.data(), static_cast<int>(msg.payload.size()))) {
        return;
    }
    const bool is_client = (msg.origin == VehicleChannel::SendOrigin::kClient);
    const absl::MutexLock lock(&origin_mutex_);
    if (parsed.msg_type() == vhal_proto::GET_CONFIG_ALL_CMD) {
        if (pending_config_is_client_.size() >= kMaxPendingOrigins) {
            pending_config_is_client_.pop_front();
        }
        pending_config_is_client_.push_back(is_client);
    } else if (parsed.msg_type() == vhal_proto::GET_PROPERTY_ALL_CMD) {
        if (pending_property_origins_.size() >= kMaxPendingOrigins) {
            pending_property_origins_.pop_front();
        }
        pending_property_origins_.push_back({is_client, ++next_property_seq_});
    }
}

void CarServiceImpl::OnGuestConnected(bool connected) {
    if (!connected) {
        uint64_t next_min_seq = 0;
        {
            const absl::MutexLock lock(&origin_mutex_);
            pending_config_is_client_.clear();
            pending_property_origins_.clear();
            next_min_seq = next_property_seq_ + 1U;
        }
        StreamEvent reset_event;
        reset_event.kind = StreamEvent::Kind::kDisconnected;
        reset_event.deliver_to_initialized = false;
        reset_event.property_seq = next_min_seq;
        stream_events_.FireEvent(reset_event);
        return;
    }
    if (uninitialized_subscribers_.load(std::memory_order_acquire) > 0U) {
        RequestSnapshotIfConnected();
    }
}

void CarServiceImpl::OnGuestMessage(const std::string& raw) {
    if (raw.size() > kMaxInboundMessageBytes) {
        LOG(WARNING) << "Dropping " << raw.size() << "-byte guest VHAL message exceeding "
                     << kMaxInboundMessageBytes << "-byte limit.";
        return;
    }
    if (stream_events_.CallbackCount() == 0U) {
        const absl::MutexLock lock(&origin_mutex_);
        if (pending_config_is_client_.empty() && pending_property_origins_.empty()) {
            return;
        }
    }

    StreamEvent ev;
    ev.payload = std::make_shared<const std::string>(raw);

    vhal_proto::EmulatorMessage parsed;
    if (!parsed.ParseFromArray(raw.data(), static_cast<int>(raw.size()))) {
        ev.parsed_ok = false;
        stream_events_.FireEvent(ev);
        return;
    }

    switch (parsed.msg_type()) {
    case vhal_proto::GET_CONFIG_ALL_RESP: {
        ev.kind = StreamEvent::Kind::kConfigAllResp;
        const absl::MutexLock lock(&origin_mutex_);
        if (!pending_config_is_client_.empty()) {
            ev.deliver_to_initialized = pending_config_is_client_.front();
            pending_config_is_client_.pop_front();
        }
        break;
    }
    case vhal_proto::GET_PROPERTY_ALL_RESP: {
        ev.kind = StreamEvent::Kind::kPropertyAllResp;
        ev.snapshot_ok = !parsed.has_status() || parsed.status() == vhal_proto::RESULT_OK;
        const absl::MutexLock lock(&origin_mutex_);
        if (!pending_property_origins_.empty()) {
            const PendingPropertyOrigin pending = pending_property_origins_.front();
            pending_property_origins_.pop_front();
            ev.deliver_to_initialized = pending.is_client;
            ev.property_seq = pending.seq;
        }
        break;
    }
    case vhal_proto::SET_PROPERTY_ASYNC:
        ev.kind = StreamEvent::Kind::kAsyncUpdate;
        break;
    default:
        ev.kind = StreamEvent::Kind::kOther;
        break;
    }
    stream_events_.FireEvent(ev);
}

}  // namespace android::emulation::control::incubating
