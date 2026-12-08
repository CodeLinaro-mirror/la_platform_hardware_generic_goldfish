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

#include "goldfish/legacy/adb_qemud_service.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/strings/str_format.h"
#include "absl/strings/str_join.h"
#include "absl/synchronization/mutex.h"

#include "goldfish/adb/adb_host_server.h"
#include "goldfish/adb/adb_message_logger.h"
#include "goldfish/async/async_socket.h"
#include "goldfish/async/async_socket_server.h"
#include "goldfish/async/event_loop.h"
#include "goldfish/async/libuv_socket_factory.h"
#include "goldfish/devices/cable/cable.h"
#include "goldfish/legacy/adb_qemud_pipe_plug.h"
#include "goldfish/network/endpoint.h"
#include "goldfish/network/ip_address.h"
#include "goldfish/network/ip_endpoint.h"
#include "vsock_port_fwd_internal.h"

namespace goldfish::legacy {

void AdbQemudService::DefaultHostAdbNotify(uint16_t adb_port) {
    const int adb_server_port = adb::AdbHostServer::getClientPort();
    LOG(WARNING) << "Notifying adb server on port " << adb_server_port
                 << " that adbd is available on localhost:" << adb_port;
    adb::AdbHostServer::notify(adb_port, adb_server_port);
}

std::shared_ptr<async::AsyncSocketServer> AdbQemudService::DefaultServerFactory(
        async::EventLoop* loop, const network::Endpoint& endpoint,
        async::AsyncSocketServer::ConnectCallback on_connect) {
    async::LibuvAsyncSocketFactory factory;
    return factory.CreateServer(loop, endpoint, std::move(on_connect));
}

std::shared_ptr<AdbQemudService> AdbQemudService::Create(async::EventLoop* client_loop,
                                                         uint16_t adb_port,
                                                         HostAdbNotifyFn host_adb_notify_fn,
                                                         ServerFactory server_factory) {
    return std::make_shared<AdbQemudService>(Private{}, client_loop, adb_port,
                                             std::move(host_adb_notify_fn),
                                             std::move(server_factory));
}

std::shared_ptr<AdbQemudService> AdbQemudService::Create(async::EventLoop* client_loop,
                                                         uint16_t adb_port, int serial_number,
                                                         bool monitor_adb,
                                                         HostAdbNotifyFn host_adb_notify_fn,
                                                         ServerFactory server_factory) {
    return std::make_shared<AdbQemudService>(Private{}, client_loop, adb_port, serial_number,
                                             monitor_adb, std::move(host_adb_notify_fn),
                                             std::move(server_factory));
}

AdbQemudService::AdbQemudService(Private, async::EventLoop* client_loop, uint16_t adb_port,
                                 HostAdbNotifyFn host_adb_notify_fn, ServerFactory server_factory)
        : AdbQemudService(Private{}, client_loop, adb_port, /*serial_number=*/0,
                          /*monitor_adb=*/false, std::move(host_adb_notify_fn),
                          std::move(server_factory)) {}

AdbQemudService::AdbQemudService(Private, async::EventLoop* client_loop, uint16_t adb_port,
                                 int serial_number, bool monitor_adb,
                                 HostAdbNotifyFn host_adb_notify_fn, ServerFactory server_factory)
        : client_loop_(client_loop)
        , host_adb_notify_fn_(std::move(host_adb_notify_fn))
        , server_factory_(std::move(server_factory))
        , serial_number_(serial_number)
        , adb_port_(adb_port)
        , monitor_adb_(monitor_adb) {
    DCHECK(client_loop_ != nullptr);
}

AdbQemudService::~AdbQemudService() {
    Shutdown();
}

void AdbQemudService::Shutdown() {
    if (client_loop_->IsOnLoopThread()) {
        ShutdownOnClientLoop();
        return;
    }
    client_loop_->PostAndWait([this] { ShutdownOnClientLoop(); }).IgnoreError();
}

void AdbQemudService::ShutdownOnClientLoop() {
    DCHECK(client_loop_->IsOnLoopThread());
    shutting_down_ = true;

    if (server_ != nullptr) {
        auto server = std::move(server_);
        server->Close();
    }

    auto active = std::move(active_plugs_);
    active_plugs_.clear();
    for (const auto& weak_plug : active) {
        if (auto plug = weak_plug.lock()) {
            plug->CloseHostSocket();
            if (plug->state() != AdbQemudPipePlug::State::kClosed) {
                plug->SetState(AdbQemudPipePlug::State::kClosed);
                plug->Socket()->Close();
            }
        }
    }
}

void AdbQemudService::RegisterWaitingPipe(const std::shared_ptr<AdbQemudPipePlug>& plug) {
    DCHECK(client_loop_->IsOnLoopThread());
    DCHECK(plug != nullptr);
    if (shutting_down_ || !EnsureListeningOnClientLoop(plug->guest_port())) {
        plug->SetState(AdbQemudPipePlug::State::kClosed);
        plug->Socket()->Send(AdbQemudPipePlug::kReplyKo);
        plug->Socket()->Close();
        return;
    }

    PruneExpiredPlugs();
    const bool already_active = std::any_of(
            active_plugs_.begin(), active_plugs_.end(),
            [&plug](const std::weak_ptr<AdbQemudPipePlug>& w) { return w.lock() == plug; });
    if (!already_active) {
        active_plugs_.push_back(plug);
    }

    if (!notified_host_adb_ && host_adb_notify_fn_) {
        notified_host_adb_ = true;
        const uint16_t port = listen_port();
        if (serial_number_ > 0 && port > 0) {
            const int expected_serial = static_cast<int>(port) - 1;
            if (serial_number_ != expected_serial) {
                LOG(WARNING) << "Actual and expected serial numbers differ: " << serial_number_
                             << " != " << expected_serial;
            }
        }
        host_adb_notify_fn_(port);
    }
}

void AdbQemudService::UnregisterPipe(AdbQemudPipePlug* plug) {
    DCHECK(client_loop_->IsOnLoopThread());
    DCHECK(plug != nullptr);

    active_plugs_.erase(std::remove_if(active_plugs_.begin(), active_plugs_.end(),
                                       [plug](const std::weak_ptr<AdbQemudPipePlug>& w) {
                                           const auto locked = w.lock();
                                           return !locked || locked.get() == plug;
                                       }),
                        active_plugs_.end());
    if (active_plugs_.empty()) {
        notified_host_adb_ = false;
    }
}

bool AdbQemudService::GuestReplyOverdue() const {
    DCHECK(client_loop_->IsOnLoopThread());
    return guest_reply_overdue_;
}

void AdbQemudService::SetGuestReplyOverdue(bool overdue) {
    DCHECK(client_loop_->IsOnLoopThread());
    guest_reply_overdue_ = overdue;
}

std::unique_ptr<devices::cable::IDataSniffer> AdbQemudService::CreateSniffer(
        uint16_t guest_port) const {
    const uint16_t host_port = listen_port() != 0 ? listen_port() : adb_port_;
    if (sniffer_factory_) {
        return sniffer_factory_(host_port, guest_port);
    }
    if (monitor_adb_) {
        return std::make_unique<adb::AdbLogger>(host_port, guest_port, /*verbose=*/true);
    }
    return nullptr;
}

size_t AdbQemudService::WaitingPipeCountForTesting() const {
    DCHECK(client_loop_->IsOnLoopThread());
    size_t count = 0;
    for (const auto& weak_plug : active_plugs_) {
        if (const auto plug = weak_plug.lock();
            plug != nullptr &&
            plug->state() == AdbQemudPipePlug::State::kWaitingForHostConnection) {
            ++count;
        }
    }
    return count;
}

bool AdbQemudService::OnHostConnection(std::shared_ptr<async::AsyncSocket> socket) {
    DCHECK(client_loop_->IsOnLoopThread());
    if (shutting_down_ || socket == nullptr) {
        return false;
    }

    for (const auto& weak_plug : active_plugs_) {
        if (std::shared_ptr<AdbQemudPipePlug> plug = weak_plug.lock();
            plug != nullptr &&
            plug->state() == AdbQemudPipePlug::State::kWaitingForHostConnection) {
            return plug->BindHostSocket(std::move(socket));
        }
    }

    VLOG(1) << "Rejecting incoming host ADB connection on port " << listen_port()
            << ": no waiting guest adb pipe";
    return false;
}

bool AdbQemudService::EnsureListeningOnClientLoop(uint16_t fallback_port) {
    DCHECK(client_loop_->IsOnLoopThread());
    if (shutting_down_) {
        return false;
    }
    if (server_ != nullptr) {
        return true;
    }
    if (!server_factory_) {
        LOG(ERROR) << "AdbQemudService has no server_factory configured";
        return false;
    }

    const uint16_t target_port =
            adb_port_ != 0 ? adb_port_ : (fallback_port != 0 ? fallback_port : kDefaultAdbPort);

    std::vector<network::Endpoint> endpoints;
    if (auto resolved =
                vsock::ResolveForwarderEndpoints(absl::StrFormat("localhost:%u", target_port));
        resolved.ok() && !resolved->empty()) {
        endpoints = *std::move(resolved);
    }
    const bool has_ipv4 = std::any_of(endpoints.begin(), endpoints.end(), vsock::IsIpv4Endpoint);
    const bool has_ipv6 =
            std::any_of(endpoints.begin(), endpoints.end(), [](const network::Endpoint& ep) {
                return std::holds_alternative<network::Ipv6Endpoint>(ep);
            });
    if (!has_ipv4) {
        endpoints.insert(
                endpoints.begin(),
                network::Ipv4Endpoint{.addr = network::kIPv4LoopbackAddress, .port = target_port});
    }
    if (!has_ipv6) {
        endpoints.push_back(
                network::Ipv6Endpoint{.addr = network::kIPv6LoopbackAddress, .port = target_port});
    }

    auto connect_cb = [this](std::shared_ptr<async::AsyncSocket> socket) {
        return OnHostConnection(std::move(socket));
    };

    for (const auto& endpoint : endpoints) {
        if (auto server = server_factory_(client_loop_, endpoint, connect_cb)) {
            const network::Endpoint actual_endpoint = server->GetEndpoint();
            const int bound_port = network::GetPortFromEndpoint(actual_endpoint);
            const uint16_t final_port =
                    bound_port > 0 ? static_cast<uint16_t>(bound_port) : target_port;
            listen_port_.store(final_port, std::memory_order_release);
            {
                absl::MutexLock lock(&endpoint_mu_);
                bound_endpoint_ = bound_port > 0 ? actual_endpoint : endpoint;
            }
            server_ = std::move(server);
            VLOG(1) << "AdbQemudService listening on " << network::ToString(endpoint) << " (port "
                    << final_port << ")";
            return true;
        }
        LOG(WARNING) << "Failed to bind AdbQemudService to " << network::ToString(endpoint)
                     << " (candidates: ["
                     << absl::StrJoin(endpoints, ", ", network::EndpointFormatter())
                     << "]); trying next endpoint if available";
    }

    LOG(ERROR) << "AdbQemudService failed to bind any localhost endpoint for port " << target_port;
    return false;
}

void AdbQemudService::PruneExpiredPlugs() {
    DCHECK(client_loop_->IsOnLoopThread());
    active_plugs_.erase(
            std::remove_if(active_plugs_.begin(), active_plugs_.end(),
                           [](const std::weak_ptr<AdbQemudPipePlug>& w) { return w.expired(); }),
            active_plugs_.end());
}

}  // namespace goldfish::legacy
