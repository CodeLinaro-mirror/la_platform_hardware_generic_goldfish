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
#include "android/emulation/control/incubating/modem_service.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <atomic>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "absl/base/thread_annotations.h"
#include "absl/synchronization/mutex.h"
#include "absl/synchronization/notification.h"
#include "absl/time/time.h"

#include "goldfish/async/libuv_event_loop.h"
#include "goldfish/async/testing/test_event_loop.h"
#include "goldfish/async/threaded_event_loop.h"
#include "goldfish/modem_simulator/i_modem_simulator_client.h"
#include "test/grpc_v2_service_test.h"

namespace android {
namespace emulation {
namespace control {
namespace incubating {
namespace {

using ::goldfish::grpc::v2::test::FakeWriteReactor;
using ::testing::_;
using ::testing::HasSubstr;
using ::testing::NiceMock;
using ::testing::Return;

class MockModemSimulatorClient : public ::goldfish::modem_simulator::IModemSimulatorClient {
  public:
    MOCK_METHOD(absl::StatusOr<CellInfo>, SetCellInfo, (const CellInfo&), (override));
    MOCK_METHOD(absl::StatusOr<CellInfo>, GetCellInfo, (), (override));
    MOCK_METHOD(absl::StatusOr<Call>, CreateCall, (const Call&), (override));
    MOCK_METHOD(absl::StatusOr<Call>, UpdateCall, (const Call&), (override));
    MOCK_METHOD(absl::Status, DeleteCall, (const Call&), (override));
    MOCK_METHOD(absl::StatusOr<std::vector<Call>>, ListCalls, (), (override));
    MOCK_METHOD(absl::Status, ReceiveSmsUtf8, (std::string_view, std::string_view), (override));
    MOCK_METHOD(absl::Status, ReceiveSmsEncoded, (std::vector<uint8_t>), (override));
    MOCK_METHOD(absl::Status, UpdateClock, (), (override));
};

class ModemServiceTest : public ::testing::Test {
  protected:
    void SetUp() override {
        test_loop_ = ::goldfish::async::testing::TestEventLoop::Create();
        auto mock_client = std::make_unique<NiceMock<MockModemSimulatorClient>>();
        client_ = mock_client.get();
        ON_CALL(*client_, ListCalls())
                .WillByDefault(Return(
                        std::vector<::goldfish::modem_simulator::IModemSimulatorClient::Call>{}));
        service_ = std::make_unique<ModemServiceImpl>(std::move(mock_client), test_loop_.get(),
                                                      absl::Milliseconds(100));
    }

    std::unique_ptr<::goldfish::async::testing::TestEventLoop> test_loop_;
    MockModemSimulatorClient* client_ = nullptr;
    std::unique_ptr<ModemServiceImpl> service_;
};

TEST_F(ModemServiceTest, SetCellInfo) {
    ::grpc::ServerContext context;
    CellInfo request;
    CellInfo response;

    ::goldfish::modem_simulator::IModemSimulatorClient::CellInfo mock_response;
    mock_response.standard = ::goldfish::modem_simulator::IModemSimulatorClient::CellStandard::LTE;
    mock_response.signalStrength =
            ::goldfish::modem_simulator::IModemSimulatorClient::SignalStrength::GREAT;

    EXPECT_CALL(*client_, SetCellInfo(_))
            .WillOnce([&mock_response](
                              const goldfish::modem_simulator::IModemSimulatorClient::CellInfo&
                                      passed) {
                EXPECT_FALSE(passed.signalStrength.has_value());
                EXPECT_FALSE(passed.rssi.has_value());
                return mock_response;
            });

    const auto status = service_->setCellInfo(&context, &request, &response);

    EXPECT_TRUE(status.ok());
    EXPECT_EQ(response.cell_standard(), CellInfo::CELL_STANDARD_LTE);
    EXPECT_TRUE(response.has_cell_signal_strength());
    EXPECT_EQ(response.cell_signal_strength().level(), CellSignalStrength::SIGNAL_STRENGTH_GREAT);
}

TEST_F(ModemServiceTest, SetCellInfoValidatesRssiRange) {
    ::grpc::ServerContext context;
    CellInfo bad_request;
    bad_request.mutable_cell_signal_strength()->set_rssi(42);
    CellInfo response;

    EXPECT_CALL(*client_, SetCellInfo(_)).Times(0);
    const auto bad_status = service_->setCellInfo(&context, &bad_request, &response);
    EXPECT_EQ(bad_status.error_code(), ::grpc::StatusCode::INVALID_ARGUMENT);
    EXPECT_THAT(bad_status.error_message(), HasSubstr("42"));
    EXPECT_THAT(bad_status.error_message(), HasSubstr("0..31 or 99"));

    CellInfo good_request;
    good_request.mutable_cell_signal_strength()->set_rssi(15);
    goldfish::modem_simulator::IModemSimulatorClient::CellInfo mock_response;
    mock_response.signalStrength =
            goldfish::modem_simulator::IModemSimulatorClient::SignalStrength::GOOD;
    EXPECT_CALL(*client_, SetCellInfo(_))
            .WillOnce([&mock_response](
                              const goldfish::modem_simulator::IModemSimulatorClient::CellInfo&
                                      passed) {
                EXPECT_EQ(passed.rssi, 15);
                return mock_response;
            });
    const auto good_status = service_->setCellInfo(&context, &good_request, &response);
    EXPECT_TRUE(good_status.ok()) << good_status.error_message();
    EXPECT_EQ(response.cell_signal_strength().level(), CellSignalStrength::SIGNAL_STRENGTH_GOOD);

    goldfish::modem_simulator::IModemSimulatorClient::CellInfo merged;
    merged.MergeFrom({.rssi = 15});
    EXPECT_EQ(merged.rssi, 15);
    EXPECT_EQ(merged.signalStrength,
              goldfish::modem_simulator::IModemSimulatorClient::SignalStrength::GOOD);

    // Self-merge must be idempotent and preserve rssi when both fields are populated.
    merged.MergeFrom(merged);
    EXPECT_EQ(merged.rssi, 15);
    EXPECT_EQ(merged.signalStrength,
              goldfish::modem_simulator::IModemSimulatorClient::SignalStrength::GOOD);

    merged.MergeFrom(
            {.signalStrength =
                     goldfish::modem_simulator::IModemSimulatorClient::SignalStrength::POOR});
    EXPECT_FALSE(merged.rssi.has_value());
    EXPECT_EQ(merged.signalStrength,
              goldfish::modem_simulator::IModemSimulatorClient::SignalStrength::POOR);
}

TEST_F(ModemServiceTest, GetCellInfoWithUnicodeIdentity) {
    ::grpc::ServerContext context;
    ::google::protobuf::Empty request;
    CellInfo response;

    ::goldfish::modem_simulator::IModemSimulatorClient::CellInfo mock_response;
    mock_response.standard = ::goldfish::modem_simulator::IModemSimulatorClient::CellStandard::GSM;
    mock_response.identity.operatorLong = "测试_🚀_é";
    mock_response.identity.operatorShort = "";

    EXPECT_CALL(*client_, GetCellInfo()).WillOnce(Return(mock_response));

    const auto status = service_->getCellInfo(&context, &request, &response);

    EXPECT_TRUE(status.ok());
    EXPECT_EQ(response.cell_standard(), CellInfo::CELL_STANDARD_GSM);
    EXPECT_EQ(response.cell_identity().operatoralphalong().value(), "测试_🚀_é");
    EXPECT_TRUE(response.cell_identity().has_operatoralphashort());
    EXPECT_EQ(response.cell_identity().operatoralphashort().value(), "");
}

TEST_F(ModemServiceTest, CreateUpdateDeleteAndListCalls) {
    ::grpc::ServerContext context;
    Call request;
    request.set_number("12345");
    Call response;

    ::goldfish::modem_simulator::IModemSimulatorClient::Call mock_response;
    mock_response.number = "12345";
    mock_response.direction =
            ::goldfish::modem_simulator::IModemSimulatorClient::CallDirection::INBOUND;
    mock_response.state = ::goldfish::modem_simulator::IModemSimulatorClient::CallState::ACTIVE;

    EXPECT_CALL(*client_, CreateCall(_)).WillOnce(Return(mock_response));
    ASSERT_TRUE(service_->createCall(&context, &request, &response).ok());
    EXPECT_EQ(response.number(), "12345");
    EXPECT_EQ(response.state(), Call::CALL_STATE_ACTIVE);

    mock_response.state = ::goldfish::modem_simulator::IModemSimulatorClient::CallState::HELD;
    EXPECT_CALL(*client_, UpdateCall(_)).WillOnce(Return(mock_response));
    ASSERT_TRUE(service_->updateCall(&context, &request, &response).ok());
    EXPECT_EQ(response.state(), Call::CALL_STATE_HELD);

    EXPECT_CALL(*client_, DeleteCall(_)).WillOnce(Return(absl::OkStatus()));
    ::google::protobuf::Empty empty_resp;
    ASSERT_TRUE(service_->deleteCall(&context, &request, &empty_resp).ok());

    std::vector<::goldfish::modem_simulator::IModemSimulatorClient::Call> mock_calls(2);
    mock_calls[0].number = "111";
    mock_calls[1].number = "222";
    EXPECT_CALL(*client_, ListCalls()).WillOnce(Return(mock_calls));
    ActiveCalls active_calls;
    ASSERT_TRUE(service_->listCalls(&context, &empty_resp, &active_calls).ok());
    ASSERT_EQ(active_calls.calls_size(), 2);
    EXPECT_EQ(active_calls.calls(0).number(), "111");
    EXPECT_EQ(active_calls.calls(1).number(), "222");
}

TEST_F(ModemServiceTest, ReceiveSmsUtf8AndOversizedValidation) {
    ::grpc::ServerContext context;
    SmsMessage request;
    request.set_number("123");
    request.set_text("测试_🚀_é");
    ::google::protobuf::Empty response;

    EXPECT_CALL(*client_, ReceiveSmsUtf8("123", "测试_🚀_é")).WillOnce(Return(absl::OkStatus()));
    EXPECT_TRUE(service_->receiveSms(&context, &request, &response).ok());

    SmsMessage too_long;
    too_long.set_number("123");
    too_long.set_text(std::string(1025, 'a'));
    EXPECT_CALL(*client_, ReceiveSmsUtf8(_, _)).Times(0);
    const auto status = service_->receiveSms(&context, &too_long, &response);
    EXPECT_EQ(status.error_code(), ::grpc::StatusCode::INVALID_ARGUMENT);
    EXPECT_THAT(status.error_message(), HasSubstr("1024"));
}

TEST_F(ModemServiceTest, ReceiveSmsEncodedAndErrorCases) {
    ::grpc::ServerContext context;
    SmsMessage request;
    request.set_number("123");
    request.set_encodedmessage("0123");
    ::google::protobuf::Empty response;

    const std::vector<uint8_t> expected_bytes = {0x01, 0x23};
    EXPECT_CALL(*client_, ReceiveSmsEncoded(expected_bytes)).WillOnce(Return(absl::OkStatus()));
    EXPECT_TRUE(service_->receiveSms(&context, &request, &response).ok());

    SmsMessage odd_hex;
    odd_hex.set_number("123");
    odd_hex.set_encodedmessage("012");
    EXPECT_EQ(service_->receiveSms(&context, &odd_hex, &response).error_code(),
              ::grpc::StatusCode::INVALID_ARGUMENT);

    SmsMessage non_hex;
    non_hex.set_number("123");
    non_hex.set_encodedmessage("01zz");
    EXPECT_EQ(service_->receiveSms(&context, &non_hex, &response).error_code(),
              ::grpc::StatusCode::INVALID_ARGUMENT);

    SmsMessage empty_payload;
    empty_payload.set_number("123");
    EXPECT_EQ(service_->receiveSms(&context, &empty_payload, &response).error_code(),
              ::grpc::StatusCode::INVALID_ARGUMENT);
}

TEST_F(ModemServiceTest, UpdateClock) {
    ::grpc::ServerContext context;
    ::google::protobuf::Empty request;
    ::google::protobuf::Empty response;

    EXPECT_CALL(*client_, UpdateClock()).WillOnce(Return(absl::OkStatus()));
    EXPECT_TRUE(service_->updateClock(&context, &request, &response).ok());
}

TEST_F(ModemServiceTest, ReceivePhoneEventsStreamsInitialSnapshotAndCallMutations) {
    using ClientCall = ::goldfish::modem_simulator::IModemSimulatorClient::Call;
    using ClientDir = ::goldfish::modem_simulator::IModemSimulatorClient::CallDirection;
    using ClientState = ::goldfish::modem_simulator::IModemSimulatorClient::CallState;

    std::vector<ClientCall> live_calls;
    ON_CALL(*client_, ListCalls()).WillByDefault([&live_calls]() { return live_calls; });

    auto* writer = service_->CreatePhoneEventWriter<FakeWriteReactor<PhoneEvent>>();
    ASSERT_EQ(writer->written_messages.size(), 1U);
    EXPECT_EQ(writer->written_messages[0].type(), PhoneEvent::PHONE_EVENT_TYPE_ACTIVE);
    EXPECT_TRUE(writer->written_messages[0].has_active());
    EXPECT_EQ(writer->written_messages[0].active().calls_size(), 0);
    writer->OnWriteDone(true);

    // 1. createCall pushes immediate PhoneEvent.
    EXPECT_CALL(*client_, CreateCall(_)).WillOnce([&live_calls](const ClientCall& c) {
        ClientCall created{
            .number = c.number, .direction = ClientDir::INBOUND, .state = ClientState::INCOMING};
        live_calls = {created};
        return created;
    });
    ::grpc::ServerContext ctx;
    Call call_req;
    call_req.set_number("+16505551234");
    Call call_resp;
    ASSERT_TRUE(service_->createCall(&ctx, &call_req, &call_resp).ok());
    ASSERT_EQ(writer->written_messages.size(), 2U);
    EXPECT_EQ(writer->written_messages[1].type(), PhoneEvent::PHONE_EVENT_TYPE_ACTIVE);
    ASSERT_EQ(writer->written_messages[1].active().calls_size(), 1);
    EXPECT_EQ(writer->written_messages[1].active().calls(0).number(), "+16505551234");
    EXPECT_EQ(writer->written_messages[1].active().calls(0).state(), Call::CALL_STATE_INCOMING);
    writer->OnWriteDone(true);

    // 2. deleteCall pushes immediate empty ActiveCalls event (resets Studio PhoneDialog).
    EXPECT_CALL(*client_, DeleteCall(_)).WillOnce([&live_calls](const ClientCall&) {
        live_calls.clear();
        return absl::OkStatus();
    });
    ::google::protobuf::Empty empty_resp;
    ASSERT_TRUE(service_->deleteCall(&ctx, &call_req, &empty_resp).ok());
    ASSERT_EQ(writer->written_messages.size(), 3U);
    EXPECT_EQ(writer->written_messages[2].type(), PhoneEvent::PHONE_EVENT_TYPE_ACTIVE);
    EXPECT_TRUE(writer->written_messages[2].has_active());
    EXPECT_EQ(writer->written_messages[2].active().calls_size(), 0);

    writer->OnDone();
    EXPECT_EQ(service_->ActivePhoneEventSubscribersForTesting(), 0U);
}

TEST_F(ModemServiceTest, ReceivePhoneEventsPollsGuestSideHangupAndIdlesWhenUnsubscribed) {
    using ClientCall = ::goldfish::modem_simulator::IModemSimulatorClient::Call;
    using ClientDir = ::goldfish::modem_simulator::IModemSimulatorClient::CallDirection;
    using ClientState = ::goldfish::modem_simulator::IModemSimulatorClient::CallState;

    // With 0 subscribers, advancing timer must NOT invoke ListCalls().
    EXPECT_CALL(*client_, ListCalls()).Times(0);
    test_loop_->AdvanceClock(absl::Milliseconds(500));

    std::vector<ClientCall> live_calls = {
        ClientCall{.number = "+15550001111",
                   .direction = ClientDir::INBOUND,
                   .state = ClientState::ACTIVE},
    };
    EXPECT_CALL(*client_, ListCalls()).WillRepeatedly([&live_calls]() { return live_calls; });

    auto* writer = service_->CreatePhoneEventWriter<FakeWriteReactor<PhoneEvent>>();
    ASSERT_EQ(writer->written_messages.size(), 1U);
    ASSERT_EQ(writer->written_messages[0].active().calls_size(), 1);
    writer->OnWriteDone(true);

    // Unchanged poll is deduplicated.
    test_loop_->AdvanceClock(absl::Milliseconds(100));
    EXPECT_EQ(writer->written_messages.size(), 1U);

    // Guest hangs up on device -> next poll delivers empty ActiveCalls PhoneEvent.
    live_calls.clear();
    test_loop_->AdvanceClock(absl::Milliseconds(100));
    ASSERT_EQ(writer->written_messages.size(), 2U);
    EXPECT_EQ(writer->written_messages[1].type(), PhoneEvent::PHONE_EVENT_TYPE_ACTIVE);
    EXPECT_TRUE(writer->written_messages[1].has_active());
    EXPECT_EQ(writer->written_messages[1].active().calls_size(), 0);

    writer->OnDone();
    EXPECT_EQ(service_->ActivePhoneEventSubscribersForTesting(), 0U);

    // After unsubscribe, advancing clock makes 0 ListCalls() queries.
    EXPECT_CALL(*client_, ListCalls()).Times(0);
    test_loop_->AdvanceClock(absl::Milliseconds(500));
}

TEST_F(ModemServiceTest, StaleListCallsAndRefreshDoNotOverwriteConcurrentDeleteCall) {
    using ClientCall = ::goldfish::modem_simulator::IModemSimulatorClient::Call;
    using ClientDir = ::goldfish::modem_simulator::IModemSimulatorClient::CallDirection;
    using ClientState = ::goldfish::modem_simulator::IModemSimulatorClient::CallState;

    const ClientCall active_call{
        .number = "+16505559999",
        .direction = ClientDir::INBOUND,
        .state = ClientState::ACTIVE,
    };

    absl::Mutex state_mu;
    std::vector<ClientCall> backend_calls = {active_call};

    ON_CALL(*client_, ListCalls()).WillByDefault([&]() {
        const absl::MutexLock lock(state_mu);
        return backend_calls;
    });

    auto* writer = service_->CreatePhoneEventWriter<FakeWriteReactor<PhoneEvent>>();
    ASSERT_EQ(writer->written_messages.size(), 1U);
    ASSERT_EQ(writer->written_messages[0].active().calls_size(), 1);
    writer->OnWriteDone(true);

    // Pause an in-flight listCalls() after it reads [active_call] from the backend, then run
    // deleteCall() to completion before letting the stale listCalls() commit.
    absl::Notification stale_list_captured;
    absl::Notification allow_stale_list_return;
    std::atomic<bool> intercept_once{true};

    EXPECT_CALL(*client_, ListCalls()).WillRepeatedly([&]() {
        std::vector<ClientCall> snapshot;
        {
            const absl::MutexLock lock(state_mu);
            snapshot = backend_calls;
        }
        if (intercept_once.exchange(false)) {
            stale_list_captured.Notify();
            EXPECT_TRUE(allow_stale_list_return.WaitForNotificationWithTimeout(absl::Seconds(5)));
        }
        return snapshot;
    });

    EXPECT_CALL(*client_, DeleteCall(_)).WillOnce([&](const ClientCall&) {
        const absl::MutexLock lock(state_mu);
        backend_calls.clear();
        return absl::OkStatus();
    });

    std::thread slow_list_thread([this]() {
        ::grpc::ServerContext ctx;
        ::google::protobuf::Empty req;
        ActiveCalls resp;
        EXPECT_TRUE(service_->listCalls(&ctx, &req, &resp).ok());
        EXPECT_EQ(resp.calls_size(), 1);
    });

    ASSERT_TRUE(stale_list_captured.WaitForNotificationWithTimeout(absl::Seconds(5)));

    ::grpc::ServerContext del_ctx;
    Call del_req;
    del_req.set_number("+16505559999");
    ::google::protobuf::Empty del_resp;
    ASSERT_TRUE(service_->deleteCall(&del_ctx, &del_req, &del_resp).ok());
    ASSERT_EQ(writer->written_messages.size(), 2U);
    EXPECT_EQ(writer->written_messages[1].active().calls_size(), 0);
    writer->OnWriteDone(true);

    allow_stale_list_return.Notify();
    slow_list_thread.join();

    // The stale [active_call] snapshot must not resurrect the deleted call in cached_calls_.
    EXPECT_EQ(writer->written_messages.size(), 2U);

    // Now pause createCall()'s post-mutation RefreshCachedCallsAndNotify() after it snapshots
    // [active_call], run deleteCall() concurrently, and verify RefreshCachedCallsAndNotify()
    // retries rather than overwriting [] with the stale [active_call].
    absl::Notification create_refresh_captured;
    absl::Notification allow_create_refresh_return;
    std::atomic<bool> intercept_create_refresh{false};

    EXPECT_CALL(*client_, CreateCall(_)).WillOnce([&](const ClientCall&) {
        const absl::MutexLock lock(state_mu);
        backend_calls = {active_call};
        intercept_create_refresh.store(true);
        return active_call;
    });
    EXPECT_CALL(*client_, ListCalls()).WillRepeatedly([&]() {
        std::vector<ClientCall> snapshot;
        {
            const absl::MutexLock lock(state_mu);
            snapshot = backend_calls;
        }
        if (intercept_create_refresh.exchange(false)) {
            create_refresh_captured.Notify();
            EXPECT_TRUE(
                    allow_create_refresh_return.WaitForNotificationWithTimeout(absl::Seconds(5)));
        }
        return snapshot;
    });
    EXPECT_CALL(*client_, DeleteCall(_)).WillOnce([&](const ClientCall&) {
        const absl::MutexLock lock(state_mu);
        backend_calls.clear();
        return absl::OkStatus();
    });

    std::thread slow_create_thread([this]() {
        ::grpc::ServerContext ctx;
        Call req;
        req.set_number("+16505559999");
        Call resp;
        EXPECT_TRUE(service_->createCall(&ctx, &req, &resp).ok());
    });

    ASSERT_TRUE(create_refresh_captured.WaitForNotificationWithTimeout(absl::Seconds(5)));
    ASSERT_TRUE(service_->deleteCall(&del_ctx, &del_req, &del_resp).ok());
    allow_create_refresh_return.Notify();
    slow_create_thread.join();

    // If the stale [active_call] snapshot had overwritten [], the already-subscribed writer would
    // have emitted a third event.
    EXPECT_EQ(writer->written_messages.size(), 2U);
    writer->OnDone();
}

class ThreadSafeFakeModemClient final : public ::goldfish::modem_simulator::IModemSimulatorClient {
  public:
    absl::StatusOr<CellInfo> SetCellInfo(const CellInfo& ci) override { return ci; }
    absl::StatusOr<CellInfo> GetCellInfo() override { return CellInfo{}; }

    absl::StatusOr<Call> CreateCall(const Call& call) override ABSL_LOCKS_EXCLUDED(mu_) {
        const absl::MutexLock lock(mu_);
        Call created{
            .number = call.number, .direction = CallDirection::INBOUND, .state = CallState::ACTIVE};
        calls_.push_back(created);
        return created;
    }

    absl::StatusOr<Call> UpdateCall(const Call& call) override ABSL_LOCKS_EXCLUDED(mu_) {
        const absl::MutexLock lock(mu_);
        for (auto& existing : calls_) {
            if (existing.number == call.number) {
                existing.state = call.state;
                return existing;
            }
        }
        return absl::NotFoundError("not found");
    }

    absl::Status DeleteCall(const Call& call) override ABSL_LOCKS_EXCLUDED(mu_) {
        const absl::MutexLock lock(mu_);
        for (auto it = calls_.begin(); it != calls_.end(); ++it) {
            if (it->number == call.number) {
                calls_.erase(it);
                return absl::OkStatus();
            }
        }
        return absl::NotFoundError("not found");
    }

    absl::StatusOr<std::vector<Call>> ListCalls() override ABSL_LOCKS_EXCLUDED(mu_) {
        const absl::MutexLock lock(mu_);
        return calls_;
    }

    absl::Status ReceiveSmsUtf8(std::string_view, std::string_view) override {
        return absl::OkStatus();
    }
    absl::Status ReceiveSmsEncoded(std::vector<uint8_t>) override { return absl::OkStatus(); }
    absl::Status UpdateClock() override { return absl::OkStatus(); }

  private:
    absl::Mutex mu_;
    std::vector<Call> calls_ ABSL_GUARDED_BY(mu_);
};

template <typename W>
class ConcurrentFakeReactor {
  public:
    virtual ~ConcurrentFakeReactor() = default;
    void StartWrite(const W* /*msg*/) { writes_started.fetch_add(1); }
    void Finish(::grpc::Status /*status*/) { finished.store(true); }
    virtual void OnWriteDone(bool /*ok*/) {}
    virtual void OnDone() {}
    virtual void OnCancel() {}

    std::atomic<int> writes_started{0};
    std::atomic<bool> finished{false};
};

TEST(ModemServiceConcurrencyTest, ConcurrentMutationsPollingAndSubscriberChurn) {
    auto threaded_loop = ::goldfish::async::ThreadedEventLoop::Create(
            ::goldfish::async::LibuvEventLoop::Create());
    auto service = std::make_unique<ModemServiceImpl>(std::make_unique<ThreadSafeFakeModemClient>(),
                                                      threaded_loop.get(), absl::Milliseconds(2));

    std::atomic<bool> start{false};
    std::vector<std::thread> threads;

    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&service, &start, t]() {
            while (!start.load(std::memory_order_acquire)) {
            }
            const std::string number = "+155500000" + std::to_string(t);
            for (int i = 0; i < 25; ++i) {
                ::grpc::ServerContext ctx;
                Call req;
                req.set_number(number);
                req.set_state(Call::CALL_STATE_HELD);
                Call resp;
                ::google::protobuf::Empty empty;
                (void)service->createCall(&ctx, &req, &resp);
                (void)service->updateCall(&ctx, &req, &resp);
                (void)service->deleteCall(&ctx, &req, &empty);
            }
        });
    }

    for (int s = 0; s < 2; ++s) {
        threads.emplace_back([&service, &start]() {
            while (!start.load(std::memory_order_acquire)) {
            }
            for (int i = 0; i < 15; ++i) {
                auto* writer = service->CreatePhoneEventWriter<ConcurrentFakeReactor<PhoneEvent>>();
                writer->OnCancel();
                writer->OnDone();
            }
        });
    }

    start.store(true, std::memory_order_release);
    for (auto& th : threads) {
        th.join();
    }

    EXPECT_EQ(service->ActivePhoneEventSubscribersForTesting(), 0U);
    service.reset();
    threaded_loop.reset();
}

}  // namespace
}  // namespace incubating
}  // namespace control
}  // namespace emulation
}  // namespace android
