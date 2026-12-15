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

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "absl/base/log_severity.h"
#include "absl/log/scoped_mock_log.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/synchronization/notification.h"
#include "absl/time/civil_time.h"
#include "absl/time/clock_interface.h"
#include "absl/time/simulated_clock.h"
#include "absl/time/time.h"

#include "android/status/status_matcher_macros.h"
#include "goldfish/async/event_loop.h"
#include "goldfish/async/libuv_event_loop.h"
#include "goldfish/async/testing/test_event_loop.h"
#include "goldfish/async/threaded_event_loop.h"
#include "goldfish/devices/connector_registry.h"
#include "goldfish/devices/internal/hal_plug.h"
#include "goldfish/devices/test/hal_plug_testing_friend.h"
#include "goldfish/devices/test_connector_registry.h"
#include "goldfish/legacy/at_framer.h"
#include "goldfish/legacy/gsm_pipe_plug.h"
#include "goldfish/legacy/legacy_modem.h"

namespace goldfish::legacy {
namespace {

using ::goldfish::async::testing::TestEventLoop;
using ::testing::_;
using ::testing::ElementsAre;
using ::testing::HasSubstr;
using ::testing::IsEmpty;
using ::testing::Optional;
using ::testing::StartsWith;

absl::Time FixedTestTime() {
    return absl::FromCivil(absl::CivilSecond(2026, 12, 1, 16, 16, 26), absl::UTCTimeZone());
}

std::shared_ptr<LegacyModem> MakeDeterministicModem(const bool legacy_wifi, absl::Clock& clock) {
    LegacyModemConfig config{
        .clock = clock,
        .timezone = "America/Los_Angeles",
        .time_zone_override = absl::UTCTimeZone(),
        .base_port = 5554,
        .sim_present = true,
        .legacy_wifi = legacy_wifi,
    };
    return std::make_shared<LegacyModem>(std::move(config));
}

class RecordingConnectorRegistry : public devices::TestConnectorRegistry {
  public:
    void RegisterHalDevice(std::string name, async::EventLoop* client_loop,
                           async::EventLoop* qemu_loop,
                           devices::HalDeviceFactory factory) override {
        plain_services.push_back(name);
        TestConnectorRegistry::RegisterHalDevice(std::move(name), client_loop, qemu_loop,
                                                 std::move(factory));
    }

    void RegisterHalQemuDevice(std::string name, async::EventLoop* client_loop,
                               async::EventLoop* qemu_loop,
                               devices::HalDeviceFactory factory) override {
        qemud_services.push_back(name);
        TestConnectorRegistry::RegisterHalQemuDevice(std::move(name), client_loop, qemu_loop,
                                                     std::move(factory));
    }

    std::vector<std::string> plain_services;
    std::vector<std::string> qemud_services;
};

struct RecordingHalSocket : public devices::HalSocket {
    void Send(const std::string_view data) override { received.append(data); }
    void Close() override { ++close_count; }

    std::string TakeReceived() {
        std::string out = std::move(received);
        received.clear();
        return out;
    }

    std::string received;
    int close_count = 0;
};

class GsmPipePlugTest : public ::testing::Test {
  protected:
    std::shared_ptr<GsmPipePlug> CreateAttachedPlug(
            std::shared_ptr<LegacyModem> modem,
            const std::shared_ptr<RecordingHalSocket>& guest_socket) {
        std::shared_ptr<GsmPipePlug> plug =
                GsmPipePlug::Create(client_loop_.get(), std::move(modem));
        devices::HalPlugTesting::EstablishConnection(plug.get(), guest_socket);
        return plug;
    }

    // Runs `task` where the connector registry runs the callbacks of a plug: on the client
    // loop. The plug checks that with DCHECKs.
    void RunOnClientLoop(async::EventLoop::Task task) {
        ASSERT_OK(client_loop_->Post(std::move(task)));
        client_loop_->RunAll();
    }

    void Connect(GsmPipePlug& plug) {
        RunOnClientLoop([&plug]() { plug.OnConnect(); });
    }

    void Receive(GsmPipePlug& plug, const std::string_view data) {
        RunOnClientLoop([&plug, data]() { plug.OnReceive(data); });
    }

    void Close(GsmPipePlug& plug) {
        RunOnClientLoop([&plug]() { plug.OnClose(); });
    }

    std::string SendAndReceive(GsmPipePlug& plug, RecordingHalSocket& guest_socket,
                               const std::string_view request) {
        Receive(plug, request);
        return guest_socket.TakeReceived();
    }

    std::shared_ptr<LegacyModem> MakeModem(const bool legacy_wifi) {
        return MakeDeterministicModem(legacy_wifi, clock_);
    }

    absl::SimulatedClock clock_{FixedTestTime()};
    std::unique_ptr<TestEventLoop> client_loop_ = TestEventLoop::Create("gsm_client_loop");
    std::unique_ptr<TestEventLoop> qemu_loop_ = TestEventLoop::Create("gsm_qemu_loop");
};

TEST_F(GsmPipePlugTest, RegistersAsQemudGsmServiceAndConstructsWorkingPlug) {
    RecordingConnectorRegistry registry;
    std::shared_ptr<LegacyModem> modem = MakeModem(/*legacy_wifi=*/false);

    RegisterGsmPipeService(&registry, client_loop_.get(), qemu_loop_.get(), modem);

    EXPECT_THAT(registry.plain_services, IsEmpty());
    EXPECT_THAT(registry.qemud_services, ElementsAre("gsm"));

    GsmPipePlug* const plug = registry.ConstructHalDevice<GsmPipePlug>();
    ASSERT_NE(plug, nullptr);
    std::string received;
    registry.HalSocket()->on_send = [&received](std::string_view data) { received.append(data); };
    Connect(*plug);
    Receive(*plug, "ATE0Q0V1\r");
    EXPECT_EQ(received, "OK\r");
    RunOnClientLoop([&registry]() { registry.Close(); });
}

TEST_F(GsmPipePlugTest, ReplaysApi24BootAtTranscript) {
    std::shared_ptr<LegacyModem> modem = MakeModem(/*legacy_wifi=*/false);
    auto guest = std::make_shared<RecordingHalSocket>();
    std::shared_ptr<GsmPipePlug> plug = CreateAttachedPlug(modem, guest);
    Connect(*plug);

    EXPECT_EQ(SendAndReceive(*plug, *guest, "ATE0Q0V1\r"), "OK\r");
    EXPECT_EQ(SendAndReceive(*plug, *guest, "AT+CTEC?\r"), "+CTEC: 0,f\rOK\r");
    EXPECT_EQ(SendAndReceive(*plug, *guest, "AT+CTEC=?\r"), "+CTEC: 0,1,2,3\rOK\r");
    EXPECT_EQ(SendAndReceive(*plug, *guest, "ATS0=0\rAT+CMEE=1\rAT+CREG=2\rAT+CGREG=1\r"),
              "OK\rOK\rOK\rOK\r");
    EXPECT_EQ(SendAndReceive(*plug, *guest, "AT+CMGF=0\r"),
              "%CTZV: 26/12/01:16:16:26+0:0:America!Los_Angeles\rOK\r");
    EXPECT_EQ(SendAndReceive(*plug, *guest, "AT+CFUN?\r"), "+CFUN: 0\rOK\r");
    EXPECT_EQ(SendAndReceive(*plug, *guest, "AT+CFUN=1\r"), "OK\r");
    EXPECT_EQ(SendAndReceive(*plug, *guest, "AT+CPIN?\r"), "+CPIN: READY\rOK\r");
    EXPECT_EQ(SendAndReceive(*plug, *guest, "AT+CIMI\r"), "310260000000000\rOK\r");
    EXPECT_EQ(SendAndReceive(*plug, *guest, "AT+CRSM=192,12258,0,0,15\r"),
              "+CRSM: 144,0,0000000a2fe204000fa0aa01020000\rOK\r");
    EXPECT_EQ(SendAndReceive(*plug, *guest, "AT+CRSM=176,12258,0,0,10\r"),
              "+CRSM: 144,0,98101430121181157002\rOK\r");
    EXPECT_EQ(SendAndReceive(*plug, *guest, "AT+CRSM=176,28589,0,0,4\r"),
              "+CRSM: 144,0,00000003\rOK\r");
    EXPECT_EQ(SendAndReceive(*plug, *guest, "AT+CREG?\r"), "+CREG: 2,1, \"0003\", \"005b\"\rOK\r");
    EXPECT_EQ(SendAndReceive(*plug, *guest, "AT+CGREG?\r"),
              "+CGREG: 1,1,\"0003\",\"005b\",\"000e\"\rOK\r");
    EXPECT_EQ(
            SendAndReceive(*plug, *guest, "AT+COPS=3,0;+COPS?;+COPS=3,1;+COPS?;+COPS=3,2;+COPS?\r"),
            "+COPS: 0,0,\"Android\"\r+COPS: 0,1,\"Android\"\r+COPS: 0,2,\"310260\"\rOK\r");
    EXPECT_EQ(SendAndReceive(*plug, *guest, "AT+CSQ\r"),
              "+CSQ: 12,4,90,120,80,120,4,90,100,10,30,7,200\rOK\r");
    EXPECT_EQ(SendAndReceive(*plug, *guest, "AT+CLCC\r"), "OK\r");
    EXPECT_EQ(SendAndReceive(*plug, *guest, "AT+CTEC=0,\"201\"\r"), "+CTEC: DONE\rOK\r");
    EXPECT_EQ(SendAndReceive(*plug, *guest,
                             "AT+CGDCONT=1,\"IP\",\"internet\",,0,0\rAT+CGACT=1,0\rATD*99***1#\r"),
              "OK\rOK\rOK\r");
    EXPECT_EQ(SendAndReceive(*plug, *guest, "AT+CGACT?\r"), "+CGACT: 1,1\rOK\r");
    EXPECT_EQ(SendAndReceive(*plug, *guest, "AT+CGDCONT?\r"),
              "+CGDCONT: 1,\"IP\",\"internet\",\"10.0.2.15/24\",0,0\rOK\r");

    Close(*plug);
}

TEST_F(GsmPipePlugTest, ReplaysApi30BootTranscriptWithChannelsAndPhysicalChannelConfig) {
    std::shared_ptr<LegacyModem> modem = MakeModem(/*legacy_wifi=*/true);
    auto guest = std::make_shared<RecordingHalSocket>();
    std::shared_ptr<GsmPipePlug> plug = CreateAttachedPlug(modem, guest);
    Connect(*plug);

    EXPECT_EQ(SendAndReceive(*plug, *guest, "AT+CMGF=0\r"),
              "%CTZV: 26/12/01:16:16:26+0:0:America!Los_Angeles\rOK\r");
    EXPECT_EQ(SendAndReceive(*plug, *guest, "AT+CFUN=1\rAT%CGFPCCFG=1\r"), "OK\rOK\r");

    // API 30 UPDATE RECORD (0xdc = 220) on EF_MBDN, ARA-M logical channel, and +MAI.
    const std::string mbdn_ff(64U, 'f');
    EXPECT_EQ(
            SendAndReceive(*plug, *guest, absl::StrCat("AT+CRSM=220,28615,1,4,32,", mbdn_ff, "\r")),
            "+CRSM: 144,0\rOK\r");
    EXPECT_EQ(SendAndReceive(*plug, *guest, "AT+CCHO=A00000015141434C00\r"), "1\rOK\r");
    EXPECT_TRUE(absl::StartsWith(SendAndReceive(*plug, *guest, "AT+CGLA=1,10,80caff4000\r"),
                                 "+CGLA: 144,0,FF40"));
    EXPECT_EQ(SendAndReceive(*plug, *guest, "AT+CCHC=1\r"), "+CCHC\rOK\r");
    EXPECT_EQ(SendAndReceive(*plug, *guest, "AT+MAI\r"),
              "+MAI: sleep=1000 idle=100 rx=19 tx0=5 tx1=8 tx2=2 tx3=3 tx4=3\rOK\r");

    // Legacy WiFi mode returns 192.168.200.2/24 and %CGFPCCFG piggybacks before +CSQ.
    EXPECT_EQ(SendAndReceive(*plug, *guest, "AT+CGDCONT=1,\"IP\",\"internet\",,0,0\rATD*99***1#\r"),
              "OK\rOK\r");
    EXPECT_EQ(SendAndReceive(*plug, *guest, "AT+CGDCONT?\r"),
              "+CGDCONT: 1,\"IP\",\"internet\",\"192.168.200.2/24\",0,0\rOK\r");
    EXPECT_EQ(SendAndReceive(*plug, *guest, "AT+CSQ\r"),
              "%CGFPCCFG: 1,5000,14,0,1\r%CGFPCCFG: 2,5000,14,0,1\r"
              "+CSQ: 12,4,90,120,80,120,4,90,100,10,30,7,200\rOK\r");

    Close(*plug);
}

TEST_F(GsmPipePlugTest, HandlesByteByByteSplitAndOverlongLineRecovery) {
    std::shared_ptr<LegacyModem> modem = MakeModem(/*legacy_wifi=*/false);
    auto guest = std::make_shared<RecordingHalSocket>();
    std::shared_ptr<GsmPipePlug> plug = CreateAttachedPlug(modem, guest);
    Connect(*plug);

    const std::string_view wire = "ATE0Q0V1\rAT+CFUN?\r";
    for (const char ch : wire) {
        Receive(*plug, std::string_view(&ch, 1U));
    }
    EXPECT_EQ(guest->TakeReceived(), "OK\r+CFUN: 0\rOK\r");

    const std::string overlong = std::string(AtFramer::kMaxLineBytes + 32U, 'X') + "\rAT+CFUN?\r";
    EXPECT_EQ(SendAndReceive(*plug, *guest, overlong), "ERROR\r+CFUN: 0\rOK\r");

    Close(*plug);
}

TEST_F(GsmPipePlugTest, BuffersPreConnectBytesAndFlushesOnConnect) {
    std::shared_ptr<LegacyModem> modem = MakeModem(/*legacy_wifi=*/false);
    auto guest = std::make_shared<RecordingHalSocket>();
    std::shared_ptr<GsmPipePlug> plug = CreateAttachedPlug(modem, guest);

    Receive(*plug, "ATE0Q0V1\r");
    EXPECT_EQ(guest->TakeReceived(), "");

    Connect(*plug);
    EXPECT_EQ(guest->TakeReceived(), "OK\r");
    EXPECT_EQ(guest->close_count, 0);

    Close(*plug);
}

TEST_F(GsmPipePlugTest, ClosesGuestWhenPreConnectBufferExceedsLimit) {
    static bool warning_seen = false;
    std::shared_ptr<LegacyModem> modem = MakeModem(/*legacy_wifi=*/false);
    auto guest = std::make_shared<RecordingHalSocket>();
    std::shared_ptr<GsmPipePlug> plug = CreateAttachedPlug(modem, guest);

    absl::ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
    EXPECT_CALL(log, Log(absl::LogSeverity::kWarning, _, HasSubstr("pipe:qemud:gsm")))
            .Times(warning_seen ? ::testing::AtMost(1) : ::testing::Exactly(1))
            .WillRepeatedly([]() { warning_seen = true; });
    log.StartCapturingLogs();

    const std::string oversized(GsmPipePlug::kMaxPendingToModemBytes + 1U, 'A');
    Receive(*plug, oversized);
    Connect(*plug);

    EXPECT_EQ(guest->close_count, 1);
    EXPECT_EQ(guest->TakeReceived(), "");
}

TEST_F(GsmPipePlugTest, RoutesUnsolicitedUpdatesToActivePlugAndResetsOnReconnect) {
    std::shared_ptr<LegacyModem> modem = MakeModem(/*legacy_wifi=*/false);
    auto guest1 = std::make_shared<RecordingHalSocket>();
    auto guest2 = std::make_shared<RecordingHalSocket>();

    std::shared_ptr<GsmPipePlug> plug1 = CreateAttachedPlug(modem, guest1);
    Connect(*plug1);

    modem->SendUnsolicitedTimeUpdate();
    EXPECT_EQ(guest1->received, "");  // Queued onto client_loop_, not synchronous.
    client_loop_->RunAll();
    EXPECT_EQ(guest1->TakeReceived(), "%CTZV: 26/12/01:16:16:26+0:0:America!Los_Angeles\r");

    // Reconnect: second plug takes over unsolicited sink; first plug closes.
    std::shared_ptr<GsmPipePlug> plug2 = CreateAttachedPlug(modem, guest2);
    Connect(*plug2);
    Close(*plug1);

    modem->SendUnsolicitedTimeUpdate();
    client_loop_->RunAll();
    EXPECT_EQ(guest1->TakeReceived(), "");
    EXPECT_EQ(guest2->TakeReceived(), "%CTZV: 26/12/01:16:16:26+0:0:America!Los_Angeles\r");

    // Closing unregisters the sink, so nothing is queued for the closed plug.
    Close(*plug2);
    modem->SendUnsolicitedTimeUpdate();
    EXPECT_EQ(client_loop_->TaskCount(), 0U);
}

TEST_F(GsmPipePlugTest, DropsUnsolicitedUpdateStillQueuedWhenPlugCloses) {
    std::shared_ptr<LegacyModem> modem = MakeModem(/*legacy_wifi=*/false);
    auto guest = std::make_shared<RecordingHalSocket>();
    std::shared_ptr<GsmPipePlug> plug = CreateAttachedPlug(modem, guest);
    Connect(*plug);

    // The delivery of the update is queued behind the task that closes the plug.
    RunOnClientLoop([&modem, &plug]() {
        modem->SendUnsolicitedTimeUpdate();
        plug->OnClose();
    });

    EXPECT_EQ(guest->TakeReceived(), "");
}

TEST_F(GsmPipePlugTest, DroppingPlugWithoutOnCloseSafelyIgnoresQueuedUnsolicitedTask) {
    std::shared_ptr<LegacyModem> modem = MakeModem(/*legacy_wifi=*/false);
    auto guest = std::make_shared<RecordingHalSocket>();
    {
        std::shared_ptr<GsmPipePlug> plug = CreateAttachedPlug(modem, guest);
        Connect(*plug);
        modem->SendUnsolicitedTimeUpdate();
        // Destroy plug BEFORE running the queued client_loop_ task.
    }
    guest.reset();

    // Queued task sees expired weak_ptr and exits cleanly (verified under ASan/TSan).
    client_loop_->RunAll();

    // The destructor unregistered the sink. With no sink the modem does not send the update
    // at all, so it still owes one and attaches it to the first +CSQ after the wake gap. A
    // sink left behind would have swallowed it.
    clock_.AdvanceTime(absl::Minutes(3));
    modem->SendUnsolicitedTimeUpdate();
    EXPECT_EQ(client_loop_->TaskCount(), 0U);
    EXPECT_THAT(modem->ProcessCommand("AT+CSQ"), Optional(StartsWith("%CTZV: ")));
}

TEST(GsmPipePlugConcurrencyTest, UnsolicitedDeliveryFromExternalThreadRunsOnClientLoop) {
    absl::SimulatedClock clock(FixedTestTime());
    const auto threaded_loop =
            async::ThreadedEventLoop::Create(async::LibuvEventLoop::Create("gsm_client_loop"));

    std::shared_ptr<LegacyModem> modem = MakeDeterministicModem(/*legacy_wifi=*/false, clock);
    absl::Notification delivered;
    struct ThreadSafeSocket : public devices::HalSocket {
        ThreadSafeSocket(async::EventLoop* event_loop, absl::Notification* notification)
                : loop(event_loop), done(notification) {}
        void Send(const std::string_view data) override {
            EXPECT_TRUE(loop->IsOnLoopThread());
            if (absl::StartsWith(data, "%CTZV:") && !done->HasBeenNotified()) {
                done->Notify();
            }
        }
        void Close() override {}
        async::EventLoop* loop;
        absl::Notification* done;
    };
    auto guest = std::make_shared<ThreadSafeSocket>(threaded_loop.get(), &delivered);

    std::shared_ptr<GsmPipePlug> plug = GsmPipePlug::Create(threaded_loop.get(), modem);
    devices::HalPlugTesting::EstablishConnection(plug.get(), guest);

    ASSERT_OK(threaded_loop->PostAndWait([&]() { plug->OnConnect(); }));

    std::atomic<bool> sending{true};
    std::thread sender([&]() {
        while (sending.load()) {
            modem->SendUnsolicitedTimeUpdate();
        }
    });
    const bool was_delivered = delivered.WaitForNotificationWithTimeout(absl::Seconds(5));

    // The plug closes and dies while the sender keeps producing output. A delivery in flight
    // then finds a closed plug or an expired weak_ptr; a use of the dead plug is for ASan
    // and TSan to report.
    const absl::Status closed = threaded_loop->PostAndWait([&]() {
        plug->OnClose();
        plug.reset();
    });
    sending.store(false);
    sender.join();
    ASSERT_TRUE(was_delivered);
    ASSERT_OK(closed);
}

}  // namespace
}  // namespace goldfish::legacy
