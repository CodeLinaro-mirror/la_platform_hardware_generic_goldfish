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

#include "grpc_transport.h"

#include <grpcpp/grpcpp.h>
#include <grpcpp/support/server_callback.h>
#include <grpcpp/support/status.h>
#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include "absl/base/thread_annotations.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/synchronization/mutex.h"
#include "absl/synchronization/notification.h"
#include "absl/time/time.h"

#include "android/base/system.h"
#include "android/emulation/control/emulator_grpc_client.h"
#include "emulator/plugin/netsim/packet_transport.h"
#include "goldfish/avd/avd_properties.h"
#include "goldfish/avd/fake_avd_universe.h"
#include "netsim/packet_streamer.grpc.pb.h"
#include "netsim/packet_streamer.pb.h"
#include "netsim/startup.pb.h"

namespace goldfish::netsim {
namespace {

constexpr absl::Duration kRpcTimeout = absl::Seconds(5);

class FakePacketStreamerService final : public ::netsim::packet::PacketStreamer::CallbackService {
  public:
    ::grpc::ServerBidiReactor<::netsim::packet::PacketRequest, ::netsim::packet::PacketResponse>*
    StreamPackets(::grpc::CallbackServerContext* /*context*/) override {
        return new InitialRequestReactor(this);
    }

    absl::StatusOr<::netsim::packet::PacketRequest> WaitForInitialRequest(absl::Duration timeout) {
        if (!received_.WaitForNotificationWithTimeout(timeout)) {
            return absl::DeadlineExceededError(
                    "Timed out waiting for initial StreamPackets PacketRequest");
        }
        const absl::MutexLock lock(mu_);
        return initial_request_;
    }

  private:
    class InitialRequestReactor final
            : public ::grpc::ServerBidiReactor<::netsim::packet::PacketRequest,
                                               ::netsim::packet::PacketResponse> {
      public:
        explicit InitialRequestReactor(FakePacketStreamerService* service) : service_(service) {
            StartRead(&request_);
        }

        void OnReadDone(bool ok) override {
            if (ok) {
                service_->RecordInitialRequest(request_);
                // Keep the stream open until ~NetsimTransport() cancels it so the
                // client's initial read cannot race with an immediate server Finish().
                StartRead(&request_);
            } else {
                Finish(::grpc::Status::CANCELLED);
            }
        }

        void OnDone() override { delete this; }

      private:
        FakePacketStreamerService* service_;
        ::netsim::packet::PacketRequest request_;
    };

    void RecordInitialRequest(const ::netsim::packet::PacketRequest& request) {
        bool should_notify = false;
        {
            const absl::MutexLock lock(mu_);
            if (!has_initial_request_) {
                initial_request_ = request;
                has_initial_request_ = true;
                should_notify = true;
            }
        }
        if (should_notify) {
            received_.Notify();
        }
    }

    absl::Mutex mu_;
    ::netsim::packet::PacketRequest initial_request_ ABSL_GUARDED_BY(mu_);
    bool has_initial_request_ ABSL_GUARDED_BY(mu_){false};
    absl::Notification received_;
};

class ScopedPacketStreamerServer {
  public:
    ScopedPacketStreamerServer() {
        ::grpc::ServerBuilder builder;
        builder.AddListeningPort("localhost:0", ::grpc::InsecureServerCredentials(), &port_);
        builder.RegisterService(&service_);
        server_ = builder.BuildAndStart();
    }

    ~ScopedPacketStreamerServer() {
        if (server_) {
            server_->Shutdown(std::chrono::system_clock::now() + std::chrono::seconds(5));
        }
    }

    bool IsRunning() const { return server_ != nullptr && port_ > 0; }

    std::string Endpoint() const { return absl::StrCat("localhost:", port_); }

    absl::StatusOr<::netsim::packet::PacketRequest> WaitForInitialRequest(absl::Duration timeout) {
        return service_.WaitForInitialRequest(timeout);
    }

  private:
    int port_ = 0;
    FakePacketStreamerService service_;
    std::unique_ptr<::grpc::Server> server_;
};

NetsimTransport::GrpcClientProvider MakeConnectedClientProvider(std::string endpoint) {
    return [endpoint = std::move(endpoint)]()
                   -> absl::StatusOr<std::shared_ptr<
                           android::emulation::control::BlockingEmulatorGrpcClient>> {
        absl::StatusOr<std::unique_ptr<android::emulation::control::BlockingEmulatorGrpcClient>>
                client = android::emulation::control::EmulatorGrpcClientBuilder()
                                 .WithTargetOrDiscovery(endpoint, /*token=*/"",
                                                        /*discovery_file=*/{})
                                 .BuildBlocking();
        if (!client.ok()) {
            return client.status();
        }
        if (absl::Status status = (*client)->Connect(kRpcTimeout); !status.ok()) {
            return status;
        }
        return std::shared_ptr<android::emulation::control::BlockingEmulatorGrpcClient>(
                *std::move(client));
    };
}

TEST(GrpcTransportTest, ForwardsAvdPathInInitialDeviceInfo) {
    // Windows Server 2019 CI bots (build 10.0.17763) ignore the
    // <activeCodePage>UTF-8</activeCodePage> manifest and convert
    // std::filesystem::path::string() via CP_ACP, so fall back to an ASCII
    // path when the host code page is not UTF-8.
    const bool utf8_code_page = android::base::System::IsUtf8CodePage();
    const std::filesystem::path avd_path =
            utf8_code_page
                    ? std::filesystem::path(std::u8string_view(u8"/avd/Pixel_9_测试_🚀_é.avd"))
                    : std::filesystem::path("/avd/Pixel_9_API_37.avd");
    const std::string expected_avd_path =
            utf8_code_page ? "/avd/Pixel_9_测试_🚀_é.avd" : "/avd/Pixel_9_API_37.avd";

    auto props = std::make_unique<avd::AvdProperties>();
    props->avd_display_name = "Pixel_9_API_37";
    props->avd_content_path = avd_path;
    const avd::FakeAvdUniverse avd(std::move(props));
    ScopedPacketStreamerServer server;
    ASSERT_TRUE(server.IsRunning());

    NetsimTransport transport([](Packet& /*packet*/) { return false; },
                              MakeConnectedClientProvider(server.Endpoint()));
    const absl::Status init_status = transport.initialize(ChipConfig{.kind = ChipKind::kBluetooth});
    ASSERT_TRUE(init_status.ok()) << init_status;

    absl::StatusOr<::netsim::packet::PacketRequest> request =
            server.WaitForInitialRequest(kRpcTimeout);
    ASSERT_TRUE(request.ok()) << request.status();
    ASSERT_TRUE(request->has_initial_info());
    EXPECT_EQ(request->initial_info().device_info().avd_path(), expected_avd_path);
}

TEST(GrpcTransportTest, RejectsEmptyRecvCallbackOnInitialize) {
    NetsimTransport transport(
            PacketTransport::RecvCallback{},
            []() -> absl::StatusOr<
                         std::shared_ptr<android::emulation::control::BlockingEmulatorGrpcClient>> {
                return absl::UnavailableError("should not invoke provider when recv_cb is empty");
            });
    const absl::Status status = transport.initialize(ChipConfig{.kind = ChipKind::kBluetooth});
    EXPECT_EQ(status.code(), absl::StatusCode::kInvalidArgument) << status;
}

TEST(GrpcTransportTest, PropagatesClientProviderErrorOnInitialize) {
    const avd::FakeAvdUniverse avd(std::make_unique<avd::AvdProperties>());

    NetsimTransport transport(
            [](Packet& /*packet*/) { return false; },
            []() -> absl::StatusOr<
                         std::shared_ptr<android::emulation::control::BlockingEmulatorGrpcClient>> {
                return absl::UnavailableError("netsimd gRPC endpoint unreachable");
            });
    const absl::Status status = transport.initialize(ChipConfig{.kind = ChipKind::kBluetooth});
    EXPECT_EQ(status.code(), absl::StatusCode::kUnavailable) << status;
}

TEST(GrpcTransportTest, RejectsEmptyClientProviderOnInitialize) {
    NetsimTransport transport([](Packet& /*packet*/) { return false; },
                              NetsimTransport::GrpcClientProvider{});
    const absl::Status status = transport.initialize(ChipConfig{.kind = ChipKind::kBluetooth});
    EXPECT_EQ(status.code(), absl::StatusCode::kInvalidArgument) << status;
}

TEST(GrpcTransportTest, RejectsNullClientFromProviderOnInitialize) {
    const avd::FakeAvdUniverse avd(std::make_unique<avd::AvdProperties>());

    NetsimTransport transport(
            [](Packet& /*packet*/) { return false; },
            []() -> absl::StatusOr<
                         std::shared_ptr<android::emulation::control::BlockingEmulatorGrpcClient>> {
                return nullptr;
            });
    const absl::Status status = transport.initialize(ChipConfig{.kind = ChipKind::kBluetooth});
    EXPECT_EQ(status.code(), absl::StatusCode::kInternal) << status;
}

}  // namespace
}  // namespace goldfish::netsim
