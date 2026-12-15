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
#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "absl/base/thread_annotations.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"
#include "google/protobuf/empty.pb.h"

#include "car_service.grpc.pb.h"
#include "car_service.pb.h"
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

constexpr absl::Duration kWaitTimeout = absl::Seconds(5);
constexpr absl::Duration kQuietWait = absl::Milliseconds(100);
constexpr int32_t kTestPropId = 0x11400400;

std::string SerializeMsg(const vhal_proto::EmulatorMessage& msg) {
    std::string out;
    EXPECT_TRUE(msg.SerializeToString(&out));
    return out;
}

std::string MakeCommand(vhal_proto::MsgType type) {
    vhal_proto::EmulatorMessage msg;
    msg.set_msg_type(type);
    msg.set_status(vhal_proto::RESULT_OK);
    return SerializeMsg(msg);
}

std::string MakeConfigAllResp(int32_t prop) {
    vhal_proto::EmulatorMessage msg;
    msg.set_msg_type(vhal_proto::GET_CONFIG_ALL_RESP);
    msg.set_status(vhal_proto::RESULT_OK);
    msg.add_config()->set_prop(prop);
    return SerializeMsg(msg);
}

std::string MakePropertyAllResp(int32_t prop, int32_t val, int64_t timestamp,
                                vhal_proto::Status status) {
    vhal_proto::EmulatorMessage msg;
    msg.set_msg_type(vhal_proto::GET_PROPERTY_ALL_RESP);
    msg.set_status(status);
    if (status == vhal_proto::RESULT_OK) {
        auto* entry = msg.add_value();
        entry->set_prop(prop);
        entry->set_area_id(0);
        entry->set_timestamp(timestamp);
        entry->add_int32_values(val);
    }
    return SerializeMsg(msg);
}

std::string MakePaddedAsyncUpdate(int32_t prop, int32_t area_id, int32_t val, int64_t timestamp,
                                  size_t pad_bytes) {
    vhal_proto::EmulatorMessage msg;
    msg.set_msg_type(vhal_proto::SET_PROPERTY_ASYNC);
    msg.set_status(vhal_proto::RESULT_OK);
    auto* entry = msg.add_value();
    entry->set_prop(prop);
    entry->set_area_id(area_id);
    if (timestamp >= 0) {
        entry->set_timestamp(timestamp);
    }
    entry->add_int32_values(val);
    if (pad_bytes > 0U) {
        entry->set_bytes_value(std::string(pad_bytes, 'p'));
    }
    return SerializeMsg(msg);
}

std::string MakeAsyncUpdate(int32_t prop, int32_t val, int64_t timestamp) {
    return MakePaddedAsyncUpdate(prop, 0, val, timestamp, 0U);
}

vhal_proto::EmulatorMessage ParseMsg(const std::string& raw) {
    vhal_proto::EmulatorMessage msg;
    EXPECT_TRUE(msg.ParseFromString(raw));
    return msg;
}

class TestStreamReader final : public ::grpc::ClientReadReactor<CarEvent> {
  public:
    explicit TestStreamReader(CarService::Stub* stub)
            : TestStreamReader(stub, std::numeric_limits<size_t>::max(), /*store_payloads=*/true) {}

    TestStreamReader(CarService::Stub* stub, size_t max_auto_reads, bool store_payloads)
            : store_payloads_(store_payloads), max_auto_reads_(max_auto_reads) {
        stub->async()->receiveCarEvents(&context_, &request_, this);
        if (max_auto_reads > 0U) {
            {
                const absl::MutexLock lock(&mutex_);
                read_in_flight_ = true;
            }
            StartRead(&incoming_);
        }
        StartCall();
    }

    ~TestStreamReader() override { Close(); }

    void OnReadDone(bool ok) override {
        if (!ok) {
            const absl::MutexLock lock(&mutex_);
            read_in_flight_ = false;
            return;
        }
        bool read_next = false;
        {
            const absl::MutexLock lock(&mutex_);
            ++event_count_;
            if (store_payloads_) {
                events_.push_back(incoming_.data());
            }
            read_next = event_count_ < max_auto_reads_;
            read_in_flight_ = read_next;
        }
        if (read_next) {
            StartRead(&incoming_);
        }
    }

    void ResumeReads() {
        bool start = false;
        {
            const absl::MutexLock lock(&mutex_);
            max_auto_reads_ = std::numeric_limits<size_t>::max();
            if (!done_ && !read_in_flight_) {
                read_in_flight_ = true;
                start = true;
            }
        }
        if (start) {
            StartRead(&incoming_);
        }
    }

    void OnDone(const ::grpc::Status& status) override {
        const absl::MutexLock lock(&mutex_);
        status_ = status;
        done_ = true;
    }

    bool WaitForCount(size_t count, absl::Duration timeout) {
        const absl::MutexLock lock(&mutex_);
        auto cond = [this, count]() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex_) {
            return event_count_ >= count || done_;
        };
        mutex_.AwaitWithTimeout(absl::Condition(&cond), timeout);
        return event_count_ >= count;
    }

    bool WaitForDone(absl::Duration timeout) {
        const absl::MutexLock lock(&mutex_);
        return mutex_.AwaitWithTimeout(absl::Condition(&done_), timeout);
    }

    bool IsDone() const {
        const absl::MutexLock lock(&mutex_);
        return done_;
    }

    std::vector<std::string> Events() const {
        const absl::MutexLock lock(&mutex_);
        return events_;
    }

    ::grpc::Status Status() const {
        const absl::MutexLock lock(&mutex_);
        return status_;
    }

    void Close() {
        context_.TryCancel();
        const absl::MutexLock lock(&mutex_);
        mutex_.Await(absl::Condition(&done_));
    }

  private:
    const bool store_payloads_;
    ::grpc::ClientContext context_;
    ::google::protobuf::Empty request_;
    CarEvent incoming_;

    mutable absl::Mutex mutex_;
    size_t max_auto_reads_ ABSL_GUARDED_BY(mutex_);
    bool read_in_flight_ ABSL_GUARDED_BY(mutex_) = false;
    size_t event_count_ ABSL_GUARDED_BY(mutex_) = 0;
    std::vector<std::string> events_ ABSL_GUARDED_BY(mutex_);
    ::grpc::Status status_ ABSL_GUARDED_BY(mutex_);
    bool done_ ABSL_GUARDED_BY(mutex_) = false;
};

class CarServiceTest : public ::testing::Test {
  protected:
    void SetUp() override {
        service_ = std::make_unique<CarServiceImpl>(channel_);
        ::grpc::ServerBuilder builder;
        builder.RegisterService(service_.get());
        server_ = builder.BuildAndStart();
        ASSERT_NE(server_, nullptr);
        stub_ = CarService::NewStub(server_->InProcessChannel(::grpc::ChannelArguments()));
    }

    void TearDown() override {
        DisconnectGuest();
        stub_.reset();
        if (server_) {
            server_->Shutdown();
            server_->Wait();
            server_.reset();
        }
        service_.reset();
    }

    void ConnectGuest(bool auto_respond) {
        const VehicleChannel::ConnectionToken token =
                channel_.AttachSender([this, auto_respond](std::string_view payload) {
                    std::string copy(payload);
                    {
                        const absl::MutexLock lock(&sent_mutex_);
                        sent_to_guest_.push_back(copy);
                    }
                    if (!auto_respond) {
                        return;
                    }
                    vhal_proto::EmulatorMessage cmd;
                    if (!cmd.ParseFromString(copy)) {
                        return;
                    }
                    if (cmd.msg_type() == vhal_proto::GET_CONFIG_ALL_CMD) {
                        EmitFromGuest(MakeConfigAllResp(kTestPropId));
                    } else if (cmd.msg_type() == vhal_proto::GET_PROPERTY_ALL_CMD) {
                        EmitFromGuest(
                                MakePropertyAllResp(kTestPropId, 10, 100LL, vhal_proto::RESULT_OK));
                    }
                });
        guest_token_ = token;
    }

    void DisconnectGuest() {
        if (guest_token_ != VehicleChannel::kInvalidConnectionToken) {
            channel_.DetachSender(guest_token_);
            guest_token_ = VehicleChannel::kInvalidConnectionToken;
        }
    }

    void EmitFromGuest(const std::string& raw) { channel_.GuestMessages().FireEvent(raw); }

    bool WaitForSentCount(size_t count) {
        const absl::MutexLock lock(&sent_mutex_);
        auto cond = [this, count]() ABSL_EXCLUSIVE_LOCKS_REQUIRED(sent_mutex_) {
            return sent_to_guest_.size() >= count;
        };
        return sent_mutex_.AwaitWithTimeout(absl::Condition(&cond), kWaitTimeout);
    }

    std::vector<std::string> SentMessages() const {
        const absl::MutexLock lock(&sent_mutex_);
        return sent_to_guest_;
    }

    void ClearSentMessages() {
        const absl::MutexLock lock(&sent_mutex_);
        sent_to_guest_.clear();
    }

    VehicleChannel channel_;
    std::unique_ptr<CarServiceImpl> service_;
    std::unique_ptr<::grpc::Server> server_;
    std::unique_ptr<CarService::Stub> stub_;
    VehicleChannel::ConnectionToken guest_token_ = VehicleChannel::kInvalidConnectionToken;

    mutable absl::Mutex sent_mutex_;
    std::vector<std::string> sent_to_guest_ ABSL_GUARDED_BY(sent_mutex_);
};

TEST_F(CarServiceTest, ReceiveCarEventsEmitsInitialConfigsAndPropertiesFirst) {
    ConnectGuest(/*auto_respond=*/true);
    TestStreamReader reader(stub_.get());
    ASSERT_TRUE(reader.WaitForCount(2U, kWaitTimeout));

    EmitFromGuest(MakeAsyncUpdate(kTestPropId, 42, 200LL));
    ASSERT_TRUE(reader.WaitForCount(3U, kWaitTimeout));

    const auto events = reader.Events();
    ASSERT_EQ(events.size(), 3U);
    EXPECT_EQ(ParseMsg(events[0]).msg_type(), vhal_proto::GET_CONFIG_ALL_RESP);
    EXPECT_EQ(ParseMsg(events[1]).msg_type(), vhal_proto::GET_PROPERTY_ALL_RESP);
    EXPECT_EQ(ParseMsg(events[1]).value(0).int32_values(0), 10);
    EXPECT_EQ(ParseMsg(events[2]).msg_type(), vhal_proto::SET_PROPERTY_ASYNC);
    EXPECT_EQ(ParseMsg(events[2]).value(0).int32_values(0), 42);
}

TEST_F(CarServiceTest, OrdersSnapshotBeforeConcurrentUpdatesAndDropsStaleAsync) {
    ConnectGuest(/*auto_respond=*/false);
    TestStreamReader reader(stub_.get());
    ASSERT_TRUE(WaitForSentCount(2U));

    // Pre-snapshot updates: stale (ts 50 < 100), identical (ts 100), and racing un-timestamped.
    EmitFromGuest(MakeAsyncUpdate(kTestPropId, 1, 50LL));
    EmitFromGuest(MakeAsyncUpdate(kTestPropId, 10, 100LL));
    EmitFromGuest(MakeAsyncUpdate(kTestPropId, 99, 0LL));

    // Deliver PROPERTY_ALL before CONFIG_ALL, followed by a post-snapshot async update.
    EmitFromGuest(MakePropertyAllResp(kTestPropId, 10, 100LL, vhal_proto::RESULT_OK));
    EmitFromGuest(MakeAsyncUpdate(kTestPropId, 77, 200LL));
    EmitFromGuest(MakeConfigAllResp(kTestPropId));

    ASSERT_TRUE(reader.WaitForCount(4U, kWaitTimeout));
    EXPECT_FALSE(reader.WaitForCount(5U, kQuietWait));

    const auto events = reader.Events();
    ASSERT_EQ(events.size(), 4U);
    EXPECT_EQ(ParseMsg(events[0]).msg_type(), vhal_proto::GET_CONFIG_ALL_RESP);
    EXPECT_EQ(ParseMsg(events[1]).msg_type(), vhal_proto::GET_PROPERTY_ALL_RESP);
    EXPECT_EQ(ParseMsg(events[2]).value(0).int32_values(0), 99);
    EXPECT_EQ(ParseMsg(events[3]).value(0).int32_values(0), 77);
}

TEST_F(CarServiceTest, PreBootSubscriptionAndGuestReconnectDeliverCleanSnapshot) {
    TestStreamReader reader(stub_.get());
    EXPECT_FALSE(reader.WaitForCount(1U, kQuietWait));

    ConnectGuest(/*auto_respond=*/false);
    ASSERT_TRUE(WaitForSentCount(2U));
    EmitFromGuest(MakeConfigAllResp(111));
    EmitFromGuest(MakeAsyncUpdate(111, 5, 10LL));

    // Disconnect before PROPERTY_ALL arrives; partial snapshot state must reset.
    DisconnectGuest();
    ClearSentMessages();

    ConnectGuest(/*auto_respond=*/false);
    ASSERT_TRUE(WaitForSentCount(2U));
    EmitFromGuest(MakeConfigAllResp(222));
    EmitFromGuest(MakePropertyAllResp(222, 20, 300LL, vhal_proto::RESULT_OK));

    ASSERT_TRUE(reader.WaitForCount(2U, kWaitTimeout));
    EXPECT_FALSE(reader.WaitForCount(3U, kQuietWait));

    const auto events = reader.Events();
    EXPECT_EQ(ParseMsg(events[0]).config(0).prop(), 222);
    EXPECT_EQ(ParseMsg(events[1]).value(0).prop(), 222);
}

TEST_F(CarServiceTest, SecondSubscriberDoesNotSpamLiveSubscriberAndClientRequestsWork) {
    ConnectGuest(/*auto_respond=*/true);
    TestStreamReader sub1(stub_.get());
    ASSERT_TRUE(sub1.WaitForCount(2U, kWaitTimeout));

    TestStreamReader sub2(stub_.get());
    ASSERT_TRUE(sub2.WaitForCount(2U, kWaitTimeout));
    EXPECT_FALSE(sub1.WaitForCount(3U, kQuietWait));

    // Explicit unary GET_CONFIG_ALL_CMD reaches both live subscribers.
    ::grpc::ClientContext unary_ctx;
    CarEvent cfg_req;
    cfg_req.set_data(MakeCommand(vhal_proto::GET_CONFIG_ALL_CMD));
    ::google::protobuf::Empty empty;
    ASSERT_TRUE(stub_->sendCarEvent(&unary_ctx, cfg_req, &empty).ok());

    // Explicit streaming GET_PROPERTY_ALL_CMD reaches both live subscribers.
    ::grpc::ClientContext stream_ctx;
    auto writer = stub_->sendCarEvents(&stream_ctx, &empty);
    CarEvent prop_req;
    prop_req.set_data(MakeCommand(vhal_proto::GET_PROPERTY_ALL_CMD));
    ASSERT_TRUE(writer->Write(prop_req));
    ASSERT_TRUE(writer->WritesDone());
    ASSERT_TRUE(writer->Finish().ok());

    ASSERT_TRUE(sub1.WaitForCount(4U, kWaitTimeout));
    ASSERT_TRUE(sub2.WaitForCount(4U, kWaitTimeout));
    EXPECT_EQ(ParseMsg(sub1.Events()[2]).msg_type(), vhal_proto::GET_CONFIG_ALL_RESP);
    EXPECT_EQ(ParseMsg(sub1.Events()[3]).msg_type(), vhal_proto::GET_PROPERTY_ALL_RESP);
}

TEST_F(CarServiceTest, InternalBootProbeOnReconnectDoesNotSpamLiveSubscriber) {
    ConnectGuest(/*auto_respond=*/true);
    TestStreamReader sub(stub_.get());
    ASSERT_TRUE(sub.WaitForCount(2U, kWaitTimeout));

    DisconnectGuest();
    ConnectGuest(/*auto_respond=*/true);
    channel_.SendToGuest(MakeCommand(vhal_proto::GET_PROPERTY_ALL_CMD),
                         VehicleChannel::SendOrigin::kInternal);

    EXPECT_FALSE(sub.WaitForCount(3U, kQuietWait));
}

TEST_F(CarServiceTest, NewSubscriberIgnoresStalePreSubscriptionPropertyResponse) {
    ConnectGuest(/*auto_respond=*/false);

    // Send a GET_PROPERTY_ALL_CMD before the subscriber attaches.
    channel_.SendToGuest(MakeCommand(vhal_proto::GET_PROPERTY_ALL_CMD),
                         VehicleChannel::SendOrigin::kInternal);
    ASSERT_TRUE(WaitForSentCount(1U));

    TestStreamReader reader(stub_.get());
    ASSERT_TRUE(WaitForSentCount(3U));

    // Stale response for the earlier probe must be ignored by the new subscriber.
    EmitFromGuest(MakePropertyAllResp(kTestPropId, 1, 10LL, vhal_proto::RESULT_OK));
    EmitFromGuest(MakeConfigAllResp(kTestPropId));
    EXPECT_FALSE(reader.WaitForCount(1U, kQuietWait));

    EmitFromGuest(MakePropertyAllResp(kTestPropId, 2, 20LL, vhal_proto::RESULT_OK));
    ASSERT_TRUE(reader.WaitForCount(2U, kWaitTimeout));
    EXPECT_EQ(ParseMsg(reader.Events()[1]).value(0).int32_values(0), 2);
}

TEST_F(CarServiceTest, NonOkPropertySnapshotAndUnparseableFrameHandling) {
    ConnectGuest(/*auto_respond=*/false);
    TestStreamReader reader(stub_.get());
    ASSERT_TRUE(WaitForSentCount(2U));

    const std::string garbage = "invalid_proto_\xFF\xFF";
    EmitFromGuest(garbage);
    EmitFromGuest(MakeAsyncUpdate(kTestPropId, 33, 10LL));
    EmitFromGuest(MakeConfigAllResp(kTestPropId));
    // Populate a newer matching property inside ERROR_UNKNOWN so ev.snapshot_ok is exercised.
    vhal_proto::EmulatorMessage err_snap;
    err_snap.set_msg_type(vhal_proto::GET_PROPERTY_ALL_RESP);
    err_snap.set_status(vhal_proto::ERROR_UNKNOWN);
    auto* err_val = err_snap.add_value();
    err_val->set_prop(kTestPropId);
    err_val->set_area_id(0);
    err_val->set_timestamp(100LL);
    err_val->add_int32_values(99);
    EmitFromGuest(SerializeMsg(err_snap));

    ASSERT_TRUE(reader.WaitForCount(3U, kWaitTimeout));
    EXPECT_EQ(ParseMsg(reader.Events()[0]).msg_type(), vhal_proto::GET_CONFIG_ALL_RESP);
    EXPECT_EQ(ParseMsg(reader.Events()[1]).status(), vhal_proto::ERROR_UNKNOWN);
    EXPECT_EQ(ParseMsg(reader.Events()[2]).value(0).int32_values(0), 33);

    // Once initialized, unparseable guest frames pass through unchanged.
    EmitFromGuest(garbage);
    ASSERT_TRUE(reader.WaitForCount(4U, kWaitTimeout));
    EXPECT_EQ(reader.Events()[3], garbage);

    // Unset status (!has_status()) is treated as snapshot_ok and prunes stale async updates.
    TestStreamReader unset_reader(stub_.get());
    ASSERT_TRUE(WaitForSentCount(4U));
    EmitFromGuest(MakeAsyncUpdate(kTestPropId, 44, 10LL));
    EmitFromGuest(MakeConfigAllResp(kTestPropId));
    vhal_proto::EmulatorMessage unset_snap;
    unset_snap.set_msg_type(vhal_proto::GET_PROPERTY_ALL_RESP);
    auto* unset_val = unset_snap.add_value();
    unset_val->set_prop(kTestPropId);
    unset_val->set_area_id(0);
    unset_val->set_timestamp(100LL);
    unset_val->add_int32_values(55);
    EmitFromGuest(SerializeMsg(unset_snap));

    ASSERT_TRUE(unset_reader.WaitForCount(2U, kWaitTimeout));
    EXPECT_FALSE(unset_reader.WaitForCount(3U, kQuietWait));
}

TEST_F(CarServiceTest, RejectsEmptyAndOversizedOutboundCarEvents) {
    ::google::protobuf::Empty empty;

    // Disconnected valid send returns OK without corrupting pending origins.
    {
        ::grpc::ClientContext ctx;
        CarEvent req;
        req.set_data(MakeCommand(vhal_proto::GET_CONFIG_ALL_CMD));
        EXPECT_TRUE(stub_->sendCarEvent(&ctx, req, &empty).ok());
    }

    ConnectGuest(/*auto_respond=*/false);

    // Empty unary request -> INVALID_ARGUMENT with observed 0-byte size.
    {
        ::grpc::ClientContext ctx;
        CarEvent req;
        const ::grpc::Status status = stub_->sendCarEvent(&ctx, req, &empty);
        EXPECT_EQ(status.error_code(), ::grpc::StatusCode::INVALID_ARGUMENT);
        EXPECT_NE(status.error_message().find("0 bytes"), std::string::npos)
                << status.error_message();
        EXPECT_NE(status.error_message().find("1..2047"), std::string::npos)
                << status.error_message();
    }

    // Oversized unary request -> INVALID_ARGUMENT with observed byte count and limit.
    {
        ::grpc::ClientContext ctx;
        CarEvent req;
        req.set_data(std::string(CarServiceImpl::kMaxOutboundFrameBytes + 1U, 'x'));
        const ::grpc::Status status = stub_->sendCarEvent(&ctx, req, &empty);
        EXPECT_EQ(status.error_code(), ::grpc::StatusCode::INVALID_ARGUMENT);
        EXPECT_NE(status.error_message().find("2048 bytes"), std::string::npos)
                << status.error_message();
        EXPECT_NE(status.error_message().find("2047 bytes"), std::string::npos)
                << status.error_message();
    }

    // Exact boundary unary request -> OK.
    {
        ::grpc::ClientContext ctx;
        CarEvent req;
        req.set_data(std::string(CarServiceImpl::kMaxOutboundFrameBytes, 'a'));
        EXPECT_TRUE(stub_->sendCarEvent(&ctx, req, &empty).ok());
    }

    // Oversized streaming request -> INVALID_ARGUMENT.
    {
        ::grpc::ClientContext ctx;
        auto writer = stub_->sendCarEvents(&ctx, &empty);
        CarEvent req;
        req.set_data(std::string(CarServiceImpl::kMaxOutboundFrameBytes + 1U, 'z'));
        writer->Write(req);
        writer->WritesDone();
        EXPECT_EQ(writer->Finish().error_code(), ::grpc::StatusCode::INVALID_ARGUMENT);
    }

    ASSERT_EQ(SentMessages().size(), 1U);
    EXPECT_EQ(CarServiceImpl::kMaxOutboundFrameBytes, 2047U);
    EXPECT_EQ(SentMessages()[0].size(), 2047U);
}

TEST_F(CarServiceTest, EnforcesMaxConcurrentSubscribersLimit) {
    ConnectGuest(/*auto_respond=*/true);
    std::vector<std::unique_ptr<TestStreamReader>> readers;
    readers.reserve(CarServiceImpl::kMaxSubscribers);
    for (size_t i = 0; i < CarServiceImpl::kMaxSubscribers; ++i) {
        auto reader = std::make_unique<TestStreamReader>(stub_.get());
        ASSERT_TRUE(reader->WaitForCount(2U, kWaitTimeout)) << "subscriber " << i;
        readers.push_back(std::move(reader));
    }

    TestStreamReader rejected(stub_.get());
    ASSERT_TRUE(rejected.WaitForDone(kWaitTimeout));
    EXPECT_EQ(rejected.Status().error_code(), ::grpc::StatusCode::RESOURCE_EXHAUSTED);
    EXPECT_NE(
            rejected.Status().error_message().find(std::to_string(CarServiceImpl::kMaxSubscribers)),
            std::string::npos)
            << rejected.Status().error_message();
    EXPECT_NE(rejected.Status().error_message().find("Close another receiveCarEvents stream"),
              std::string::npos)
            << rejected.Status().error_message();

    // Cancelling an active stream releases its subscriber slot for a replacement.
    readers.pop_back();
    bool replaced = false;
    const absl::Time deadline = absl::Now() + kWaitTimeout;
    while (!replaced && absl::Now() < deadline) {
        TestStreamReader candidate(stub_.get());
        if (candidate.WaitForCount(2U, kQuietWait)) {
            replaced = true;
            break;
        }
        absl::SleepFor(absl::Milliseconds(10));
    }
    EXPECT_TRUE(replaced);
    readers.clear();

    // Cancelling an uninitialized pre-boot stream releases uninitialized_subscribers_.
    auto wait_for_uninitialized = [this](size_t expected) {
        const absl::Time wait_deadline = absl::Now() + kWaitTimeout;
        while (service_->UninitializedSubscriberCountForTesting() != expected) {
            if (absl::Now() >= wait_deadline) {
                return false;
            }
            absl::SleepFor(absl::Milliseconds(5));
        }
        return true;
    };
    DisconnectGuest();
    ClearSentMessages();
    {
        TestStreamReader pre_boot(stub_.get());
        ASSERT_TRUE(wait_for_uninitialized(1U));
    }
    ASSERT_TRUE(wait_for_uninitialized(0U));
    ConnectGuest(/*auto_respond=*/false);
    EXPECT_TRUE(SentMessages().empty());
}

TEST_F(CarServiceTest, DropsOversizedInboundMessageAndBoundsPreInitBuffer) {
    ConnectGuest(/*auto_respond=*/false);
    TestStreamReader reader(stub_.get());
    ASSERT_TRUE(WaitForSentCount(2U));

    EmitFromGuest(std::string(CarServiceImpl::kMaxInboundMessageBytes + 1U, 'b'));

    const size_t total = CarServiceImpl::kMaxBufferedPreInitEvents + 10U;
    for (size_t i = 0; i < total; ++i) {
        EmitFromGuest(MakeAsyncUpdate(kTestPropId, static_cast<int32_t>(i),
                                      static_cast<int64_t>(1000U + i)));
    }
    EmitFromGuest(MakeConfigAllResp(kTestPropId));
    EmitFromGuest(MakePropertyAllResp(kTestPropId, 0, 1LL, vhal_proto::RESULT_OK));

    const size_t expected = 2U + CarServiceImpl::kMaxBufferedPreInitEvents;
    ASSERT_TRUE(reader.WaitForCount(expected, kWaitTimeout));
    const auto events = reader.Events();
    ASSERT_EQ(events.size(), expected);
    EXPECT_EQ(ParseMsg(events[2]).value(0).int32_values(0), 10);
    EXPECT_EQ(ParseMsg(events.back()).value(0).int32_values(0), static_cast<int32_t>(total - 1U));
}

TEST_F(CarServiceTest, EnforcesPreInitBufferByteBudget) {
    ConnectGuest(/*auto_respond=*/false);
    TestStreamReader reader(stub_.get());
    ASSERT_TRUE(WaitForSentCount(2U));

    constexpr size_t kPadBytes = size_t{2} * 1024U * 1024U;
    constexpr size_t kTotalEvents = 5U;
    size_t sample_size = 0;
    for (size_t i = 0; i < kTotalEvents; ++i) {
        const std::string msg = MakePaddedAsyncUpdate(kTestPropId, 0, static_cast<int32_t>(i),
                                                      static_cast<int64_t>(1000U + i), kPadBytes);
        sample_size = msg.size();
        EmitFromGuest(msg);
    }
    EmitFromGuest(MakeConfigAllResp(kTestPropId));
    EmitFromGuest(MakePropertyAllResp(kTestPropId, 0, 1LL, vhal_proto::RESULT_OK));

    const size_t expected_kept = CarServiceImpl::kMaxBufferedPreInitBytes / sample_size;
    ASSERT_LT(expected_kept, kTotalEvents);
    ASSERT_TRUE(reader.WaitForCount(2U + expected_kept, kWaitTimeout));
    EXPECT_FALSE(reader.IsDone());
    const auto events = reader.Events();
    ASSERT_EQ(events.size(), 2U + expected_kept);
    EXPECT_EQ(ParseMsg(events[2]).value(0).int32_values(0),
              static_cast<int32_t>(kTotalEvents - expected_kept));
    EXPECT_EQ(ParseMsg(events.back()).value(0).int32_values(0),
              static_cast<int32_t>(kTotalEvents - 1U));
}

TEST_F(CarServiceTest, TerminatesStalledStreamWhenWriteQueueLimitsExceeded) {
    // Use a loopback HTTP/2 channel with BDP probing disabled so a stalled reader fills flow
    // control cleanly (gRPC's legacy InProcessChannel can orphan an in-flight StartWrite when
    // Finish() runs without a pending client StartRead). Shut down the fixture's in-process server
    // first so service_ is only registered with one active server at a time.
    stub_.reset();
    server_->Shutdown();
    server_->Wait();
    server_.reset();

    ::grpc::ServerBuilder tcp_builder;
    tcp_builder.AddChannelArgument(GRPC_ARG_HTTP2_BDP_PROBE, 0);
    tcp_builder.AddChannelArgument(GRPC_ARG_HTTP2_STREAM_LOOKAHEAD_BYTES, 16384);
    int port = 0;
    // Bind "localhost:0" (not "127.0.0.1:0") to match sibling gRPC tests: on macOS darwin-sandbox,
    // gRPC maps "127.0.0.1:0" to dual-stack "[::ffff:127.0.0.1]:0" which fails bind() with EPERM,
    // whereas "localhost:0" resolves [::1]:0 and succeeds.
    tcp_builder.AddListeningPort("localhost:0", ::grpc::InsecureServerCredentials(), &port);
    tcp_builder.RegisterService(service_.get());
    server_ = tcp_builder.BuildAndStart();
    ASSERT_NE(server_, nullptr);
    ASSERT_GT(port, 0);

    ::grpc::ChannelArguments client_args;
    client_args.SetInt(GRPC_ARG_HTTP2_BDP_PROBE, 0);
    client_args.SetInt(GRPC_ARG_HTTP2_STREAM_LOOKAHEAD_BYTES, 16384);
    stub_ = CarService::NewStub(::grpc::CreateCustomChannel("localhost:" + std::to_string(port),
                                                            ::grpc::InsecureChannelCredentials(),
                                                            client_args));

    ConnectGuest(/*auto_respond=*/true);

    // Exceed kMaxPendingWrites while the client stops issuing StartRead() after snapshot.
    {
        TestStreamReader stalled(stub_.get(), /*max_auto_reads=*/2U, /*store_payloads=*/false);
        ASSERT_TRUE(stalled.WaitForCount(2U, kWaitTimeout));
        const std::string small_msg = MakePaddedAsyncUpdate(kTestPropId, 0, 1, 200LL, 1024U);
        for (size_t i = 0; i < CarServiceImpl::kMaxPendingWrites + 128U; ++i) {
            EmitFromGuest(small_msg);
        }
        stalled.ResumeReads();
        ASSERT_TRUE(stalled.WaitForDone(kWaitTimeout));
        EXPECT_EQ(stalled.Status().error_code(), ::grpc::StatusCode::RESOURCE_EXHAUSTED);
        EXPECT_NE(stalled.Status().error_message().find(
                          std::to_string(CarServiceImpl::kMaxPendingWrites)),
                  std::string::npos)
                << stalled.Status().error_message();
        EXPECT_NE(stalled.Status().error_message().find(
                          std::to_string(CarServiceImpl::kMaxPendingWriteBytes)),
                  std::string::npos)
                << stalled.Status().error_message();
        EXPECT_NE(stalled.Status().error_message().find("resubscribe"), std::string::npos)
                << stalled.Status().error_message();
    }

    // Exceed kMaxPendingWriteBytes with far fewer than kMaxPendingWrites messages.
    {
        TestStreamReader stalled(stub_.get(), /*max_auto_reads=*/2U, /*store_payloads=*/false);
        ASSERT_TRUE(stalled.WaitForCount(2U, kWaitTimeout));
        const std::string large_msg =
                MakePaddedAsyncUpdate(kTestPropId, 0, 2, 300LL, size_t{2} * 1024U * 1024U);
        const size_t burst = (CarServiceImpl::kMaxPendingWriteBytes / large_msg.size()) + 4U;
        for (size_t i = 0; i < burst; ++i) {
            EmitFromGuest(large_msg);
        }
        stalled.ResumeReads();
        ASSERT_TRUE(stalled.WaitForDone(kWaitTimeout));
        EXPECT_EQ(stalled.Status().error_code(), ::grpc::StatusCode::RESOURCE_EXHAUSTED);
        EXPECT_NE(stalled.Status().error_message().find(
                          std::to_string(CarServiceImpl::kMaxPendingWrites)),
                  std::string::npos)
                << stalled.Status().error_message();
        EXPECT_NE(stalled.Status().error_message().find(
                          std::to_string(CarServiceImpl::kMaxPendingWriteBytes)),
                  std::string::npos)
                << stalled.Status().error_message();
        EXPECT_NE(stalled.Status().error_message().find("resubscribe"), std::string::npos)
                << stalled.Status().error_message();
    }
}

TEST_F(CarServiceTest, SustainedStreamingReleasesPendingWriteQuota) {
    ConnectGuest(/*auto_respond=*/true);
    TestStreamReader reader(stub_.get(), std::numeric_limits<size_t>::max(),
                            /*store_payloads=*/false);
    ASSERT_TRUE(reader.WaitForCount(2U, kWaitTimeout));

    size_t expected_count = 2U;
    const std::string small_msg = MakeAsyncUpdate(kTestPropId, 1, 200LL);
    constexpr size_t kSmallBatch = 300U;
    for (size_t batch = 0; batch < 4U; ++batch) {
        for (size_t i = 0; i < kSmallBatch; ++i) {
            EmitFromGuest(small_msg);
        }
        expected_count += kSmallBatch;
        ASSERT_TRUE(reader.WaitForCount(expected_count, kWaitTimeout)) << "small batch " << batch;
    }

    const std::string large_msg =
            MakePaddedAsyncUpdate(kTestPropId, 0, 2, 300LL, size_t{2} * 1024U * 1024U);
    constexpr size_t kLargeBatch = 4U;
    for (size_t batch = 0; batch < 4U; ++batch) {
        for (size_t i = 0; i < kLargeBatch; ++i) {
            EmitFromGuest(large_msg);
        }
        expected_count += kLargeBatch;
        ASSERT_TRUE(reader.WaitForCount(expected_count, kWaitTimeout)) << "large batch " << batch;
    }
    EXPECT_FALSE(reader.IsDone());
}

TEST_F(CarServiceTest, PreInitDedupHandlesEqualTimestampAreaIdAndRevert) {
    ConnectGuest(/*auto_respond=*/false);
    TestStreamReader reader(stub_.get());
    ASSERT_TRUE(WaitForSentCount(2U));

    // A (dropped) -> B (equal ts, differs: kept) -> A (revert after kept B: must stay kept),
    // plus a distinct non-zero area_id with the same prop/val/ts (must stay kept).
    EmitFromGuest(MakePaddedAsyncUpdate(kTestPropId, 0, 10, 100LL, 0U));
    EmitFromGuest(MakePaddedAsyncUpdate(kTestPropId, 0, 11, 100LL, 0U));
    EmitFromGuest(MakePaddedAsyncUpdate(kTestPropId, 0, 10, 100LL, 0U));
    EmitFromGuest(MakePaddedAsyncUpdate(kTestPropId, 2, 10, 100LL, 0U));
    EmitFromGuest(MakePropertyAllResp(kTestPropId, 10, 100LL, vhal_proto::RESULT_OK));
    EmitFromGuest(MakeConfigAllResp(kTestPropId));

    ASSERT_TRUE(reader.WaitForCount(5U, kWaitTimeout));
    EXPECT_FALSE(reader.WaitForCount(6U, kQuietWait));
    const auto events = reader.Events();
    ASSERT_EQ(events.size(), 5U);
    EXPECT_EQ(ParseMsg(events[2]).value(0).int32_values(0), 11);
    EXPECT_EQ(ParseMsg(events[3]).value(0).int32_values(0), 10);
    EXPECT_EQ(ParseMsg(events[4]).value(0).area_id(), 2);
}

TEST_F(CarServiceTest, PreInitDedupKeepsMultiValueEntriesAndSubsequentRevert) {
    constexpr int32_t kSecondPropId = kTestPropId + 1;
    ConnectGuest(/*auto_respond=*/false);
    TestStreamReader reader(stub_.get());
    ASSERT_TRUE(WaitForSentCount(2U));

    // 2-value async update: first entry matches snapshot (10 @ ts 100), second differs (21 vs 20).
    // Both keys must be recorded in kept_keys so a following revert for the first entry is kept.
    vhal_proto::EmulatorMessage multi_async;
    multi_async.set_msg_type(vhal_proto::SET_PROPERTY_ASYNC);
    multi_async.set_status(vhal_proto::RESULT_OK);
    auto* entry0 = multi_async.add_value();
    entry0->set_prop(kTestPropId);
    entry0->set_area_id(0);
    entry0->set_timestamp(100LL);
    entry0->add_int32_values(10);
    auto* entry1 = multi_async.add_value();
    entry1->set_prop(kSecondPropId);
    entry1->set_area_id(0);
    entry1->set_timestamp(100LL);
    entry1->add_int32_values(21);
    EmitFromGuest(SerializeMsg(multi_async));
    EmitFromGuest(MakeAsyncUpdate(kTestPropId, 10, 100LL));

    vhal_proto::EmulatorMessage snap;
    snap.set_msg_type(vhal_proto::GET_PROPERTY_ALL_RESP);
    snap.set_status(vhal_proto::RESULT_OK);
    auto* snap0 = snap.add_value();
    snap0->set_prop(kTestPropId);
    snap0->set_area_id(0);
    snap0->set_timestamp(100LL);
    snap0->add_int32_values(10);
    auto* snap1 = snap.add_value();
    snap1->set_prop(kSecondPropId);
    snap1->set_area_id(0);
    snap1->set_timestamp(100LL);
    snap1->add_int32_values(20);
    EmitFromGuest(SerializeMsg(snap));
    EmitFromGuest(MakeConfigAllResp(kTestPropId));

    ASSERT_TRUE(reader.WaitForCount(4U, kWaitTimeout));
    EXPECT_FALSE(reader.WaitForCount(5U, kQuietWait));
    const auto events = reader.Events();
    ASSERT_EQ(events.size(), 4U);
    EXPECT_EQ(ParseMsg(events[2]).value_size(), 2);
    EXPECT_EQ(ParseMsg(events[3]).value_size(), 1);
    EXPECT_EQ(ParseMsg(events[3]).value(0).prop(), kTestPropId);
    EXPECT_EQ(ParseMsg(events[3]).value(0).int32_values(0), 10);
}

TEST_F(CarServiceTest, PreInitBuffersClientDuplicatesAndOtherAndDrainsIdleOrigins) {
    ConnectGuest(/*auto_respond=*/false);
    ::google::protobuf::Empty empty;
    auto send_client_cmd = [&](vhal_proto::MsgType type) {
        ::grpc::ClientContext ctx;
        CarEvent req;
        req.set_data(MakeCommand(type));
        ASSERT_TRUE(stub_->sendCarEvent(&ctx, req, &empty).ok());
    };

    // With 0 subscribers, responses must still drain pending origins.
    channel_.SendToGuest(MakeCommand(vhal_proto::GET_CONFIG_ALL_CMD),
                         VehicleChannel::SendOrigin::kInternal);
    channel_.SendToGuest(MakeCommand(vhal_proto::GET_PROPERTY_ALL_CMD),
                         VehicleChannel::SendOrigin::kInternal);
    EmitFromGuest(MakeConfigAllResp(1));
    EmitFromGuest(MakePropertyAllResp(1, 1, 1LL, vhal_proto::RESULT_OK));

    // Duplicate pre-init CONFIG_ALL: internal dropped, client buffered, kOther buffered.
    {
        TestStreamReader reader(stub_.get());
        ASSERT_TRUE(WaitForSentCount(4U));
        channel_.SendToGuest(MakeCommand(vhal_proto::GET_CONFIG_ALL_CMD),
                             VehicleChannel::SendOrigin::kInternal);
        send_client_cmd(vhal_proto::GET_CONFIG_ALL_CMD);

        EmitFromGuest(MakeConfigAllResp(10));
        EmitFromGuest(MakeConfigAllResp(11));                       // internal duplicate -> dropped
        EmitFromGuest(MakeConfigAllResp(12));                       // client duplicate -> buffered
        EmitFromGuest(MakeCommand(vhal_proto::SET_PROPERTY_RESP));  // kOther -> buffered
        EmitFromGuest(MakePropertyAllResp(10, 5, 10LL, vhal_proto::RESULT_OK));

        ASSERT_TRUE(reader.WaitForCount(4U, kWaitTimeout));
        const auto events = reader.Events();
        EXPECT_EQ(ParseMsg(events[0]).config(0).prop(), 10);
        EXPECT_EQ(ParseMsg(events[1]).msg_type(), vhal_proto::GET_PROPERTY_ALL_RESP);
        EXPECT_EQ(ParseMsg(events[2]).config(0).prop(), 12);
        EXPECT_EQ(ParseMsg(events[3]).msg_type(), vhal_proto::SET_PROPERTY_RESP);
    }

    // Duplicate pre-init PROPERTY_ALL: internal dropped, client buffered.
    {
        ClearSentMessages();
        TestStreamReader reader(stub_.get());
        ASSERT_TRUE(WaitForSentCount(2U));
        channel_.SendToGuest(MakeCommand(vhal_proto::GET_PROPERTY_ALL_CMD),
                             VehicleChannel::SendOrigin::kInternal);
        send_client_cmd(vhal_proto::GET_PROPERTY_ALL_CMD);

        EmitFromGuest(MakePropertyAllResp(20, 1, 10LL, vhal_proto::RESULT_OK));
        EmitFromGuest(MakePropertyAllResp(20, 2, 20LL, vhal_proto::RESULT_OK));  // internal -> drop
        EmitFromGuest(MakePropertyAllResp(20, 3, 30LL, vhal_proto::RESULT_OK));  // client -> keep
        EmitFromGuest(MakeConfigAllResp(20));

        ASSERT_TRUE(reader.WaitForCount(3U, kWaitTimeout));
        const auto events = reader.Events();
        EXPECT_EQ(ParseMsg(events[0]).config(0).prop(), 20);
        EXPECT_EQ(ParseMsg(events[1]).value(0).int32_values(0), 1);
        EXPECT_EQ(ParseMsg(events[2]).value(0).int32_values(0), 3);
    }
}

TEST_F(CarServiceTest, ConcurrentGuestMessagesPreserveSnapshotOrdering) {
    ConnectGuest(/*auto_respond=*/false);
    TestStreamReader reader(stub_.get());
    ASSERT_TRUE(WaitForSentCount(2U));

    constexpr size_t kProducerThreads = 3U;
    constexpr size_t kMsgsPerThread = 50U;
    std::atomic<bool> start{false};
    std::vector<std::thread> threads;
    threads.reserve(kProducerThreads + 1U);

    threads.emplace_back([&]() {
        while (!start.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        EmitFromGuest(MakeConfigAllResp(kTestPropId));
        EmitFromGuest(MakePropertyAllResp(kTestPropId, 1, 1LL, vhal_proto::RESULT_OK));
    });
    for (size_t t = 0; t < kProducerThreads; ++t) {
        threads.emplace_back([&, t]() {
            while (!start.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            for (size_t i = 0; i < kMsgsPerThread; ++i) {
                const int32_t val = static_cast<int32_t>(t * kMsgsPerThread + i);
                EmitFromGuest(MakePaddedAsyncUpdate(kTestPropId, 0, val,
                                                    static_cast<int64_t>(100 + val), i % 64U));
            }
        });
    }
    start.store(true, std::memory_order_release);
    for (auto& thread : threads) {
        thread.join();
    }

    constexpr size_t kExpected = 2U + kProducerThreads * kMsgsPerThread;
    ASSERT_TRUE(reader.WaitForCount(kExpected, kWaitTimeout));
    const auto events = reader.Events();
    ASSERT_EQ(events.size(), kExpected);
    EXPECT_EQ(ParseMsg(events[0]).msg_type(), vhal_proto::GET_CONFIG_ALL_RESP);
    EXPECT_EQ(ParseMsg(events[1]).msg_type(), vhal_proto::GET_PROPERTY_ALL_RESP);
    for (size_t i = 2U; i < events.size(); ++i) {
        EXPECT_EQ(ParseMsg(events[i]).msg_type(), vhal_proto::SET_PROPERTY_ASYNC);
    }
}

TEST_F(CarServiceTest, ConcurrentEmitsClientSendsAndSubscribeCancelStress) {
    ConnectGuest(/*auto_respond=*/true);
    std::atomic<bool> start{false};
    std::atomic<bool> stop{false};

    std::thread emitter([&]() {
        while (!start.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        int32_t seq = 0;
        while (!stop.load(std::memory_order_acquire)) {
            EmitFromGuest(MakeAsyncUpdate(kTestPropId, seq, static_cast<int64_t>(200 + seq)));
            ++seq;
        }
    });
    std::thread sender([&]() {
        while (!start.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        const std::string cmd = MakeCommand(vhal_proto::SET_PROPERTY_CMD);
        ::google::protobuf::Empty empty;
        for (int i = 0; i < 15; ++i) {
            ::grpc::ClientContext unary_ctx;
            CarEvent req;
            req.set_data(cmd);
            EXPECT_TRUE(stub_->sendCarEvent(&unary_ctx, req, &empty).ok());

            ::grpc::ClientContext stream_ctx;
            auto writer = stub_->sendCarEvents(&stream_ctx, &empty);
            writer->Write(req);
            writer->WritesDone();
            EXPECT_TRUE(writer->Finish().ok());
        }
    });
    std::thread churn([&]() {
        while (!start.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        for (int i = 0; i < 15; ++i) {
            TestStreamReader sub(stub_.get(), std::numeric_limits<size_t>::max(),
                                 /*store_payloads=*/false);
            sub.WaitForCount(2U, absl::Milliseconds(50));
        }
    });

    start.store(true, std::memory_order_release);
    sender.join();
    churn.join();
    stop.store(true, std::memory_order_release);
    emitter.join();
}

TEST_F(CarServiceTest, OversizedSendDroppedByTransportDoesNotDesyncOriginQueue) {
    // Mirrors the sender installed by VehicleDevice::OnConnect().
    guest_token_ = channel_.AttachSender([this](std::string_view payload) {
        ASSERT_LE(payload.size(), VehicleChannel::kMaxOutboundPayloadBytes);
        vhal_proto::EmulatorMessage cmd;
        if (!cmd.ParseFromArray(payload.data(), static_cast<int>(payload.size()))) {
            return;
        }
        if (cmd.msg_type() == vhal_proto::GET_CONFIG_ALL_CMD) {
            EmitFromGuest(MakeConfigAllResp(kTestPropId));
        } else if (cmd.msg_type() == vhal_proto::GET_PROPERTY_ALL_CMD) {
            EmitFromGuest(MakePropertyAllResp(kTestPropId, 10, 100LL, vhal_proto::RESULT_OK));
        }
    });

    TestStreamReader reader(stub_.get());
    ASSERT_TRUE(reader.WaitForCount(2U, kWaitTimeout));

    // A command that exceeds the guest pipe limit must not enter the origin queue, or the response
    // to the next client request would be attributed to it and dropped.
    vhal_proto::EmulatorMessage oversized_cmd;
    oversized_cmd.set_msg_type(vhal_proto::GET_PROPERTY_ALL_CMD);
    oversized_cmd.set_status(vhal_proto::RESULT_OK);
    auto* entry = oversized_cmd.add_value();
    entry->set_prop(kTestPropId);
    entry->set_bytes_value(std::string(VehicleChannel::kMaxOutboundPayloadBytes + 1U, 'x'));
    EXPECT_FALSE(channel_.SendToGuest(SerializeMsg(oversized_cmd),
                                      VehicleChannel::SendOrigin::kInternal));

    ::grpc::ClientContext ctx;
    CarEvent req;
    req.set_data(MakeCommand(vhal_proto::GET_PROPERTY_ALL_CMD));
    ::google::protobuf::Empty empty;
    ASSERT_TRUE(stub_->sendCarEvent(&ctx, req, &empty).ok());

    EXPECT_TRUE(reader.WaitForCount(3U, kWaitTimeout));
}

}  // namespace
}  // namespace android::emulation::control::incubating
