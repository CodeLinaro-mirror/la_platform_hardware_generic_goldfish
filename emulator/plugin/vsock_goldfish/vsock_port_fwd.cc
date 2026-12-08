// Copyright 2024 The Android Open Source Project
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
#include "goldfish/vsock/vsock_port_fwd.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_format.h"
#include "absl/strings/str_join.h"

#include "goldfish/async/async_socket.h"
#include "goldfish/async/async_socket_factory.h"
#include "goldfish/async/async_socket_server.h"
#include "goldfish/async/event_loop.h"
#include "goldfish/async/libuv_event_loop.h"
#include "goldfish/async/libuv_socket_factory.h"
#include "goldfish/async/qemu_event_loop.h"
#include "goldfish/async/threaded_event_loop.h"
#include "goldfish/avd/avd_info.h"
#include "goldfish/avd/global_event_loop.h"
#include "goldfish/devices/cable/cable.h"
#include "goldfish/devices/connection_awaiter.h"
#include "goldfish/devices/hal_plug_factory.h"
#include "goldfish/network/dns_resolver.h"
#include "goldfish/network/endpoint.h"
#include "goldfish/vsock/connect.h"
#include "host_to_guest_connection.h"
#include "vsock_port_fwd_internal.h"

// clang-format off
// IWYU pragma: begin_keep
extern "C" {
#include "qom/object.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "qemu/typedefs.h"
}

// Remove windows compatibility defines.
#ifdef _WIN32
#undef send
#undef connect
#undef close
#undef socket
#endif

// IWYU pragma: end_keep
// clang-format on

// Vlog debug level.
#define VLOG_DBG 1
#define VLOG_TRACE 2

namespace {

using goldfish::async::AsyncSocketFactory;
using goldfish::async::EventLoop;
using goldfish::async::LibuvAsyncSocketFactory;
using goldfish::async::LibuvEventLoop;
using goldfish::async::QemuEventLoop;
using goldfish::async::ThreadedEventLoop;
using goldfish::avd_universe::guest_status::GuestStatus;
using goldfish::devices::ConnectionAwaiter;
using goldfish::devices::HalPlugFactory;
using goldfish::devices::cable::IPlug;
using goldfish::devices::cable::SocketPtr;
using goldfish::network::Endpoint;
using goldfish::vsock::HostToGuestConnection;

std::optional<std::vector<Endpoint>> ResolveForwarderEndpointsOrSetError(const std::string& address,
                                                                         Error** errp) {
    auto endpoints = goldfish::vsock::ResolveForwarderEndpoints(address);
    if (!endpoints.ok()) {
        error_setg(errp, "%s", std::string(endpoints.status().message()).c_str());
        return std::nullopt;
    }
    return *std::move(endpoints);
}

void SetPortProperty(Visitor* v, const char* name, int* port, Error** errp) {
    uint32_t value;
    if (!visit_type_uint32(v, name, &value, errp)) {
        return;
    }
    if (value > 65535) {
        error_setg(errp, "Invalid %s %u: port number must be between 0 and 65535", name, value);
        return;
    }
    *port = static_cast<int>(value);
}

/**
 * @brief This class implements a proxy that forwards traffic between a TCP port
 * on the host and a vsock port on the guest.
 *
 * The host TCP port is bound on creation, and incoming connections are closed
 * immediately until the guest vsock port is reachable.
 */
class VSockProxyImpl {
    struct Private {};

  public:
    static absl::StatusOr<std::unique_ptr<VSockProxyImpl>> Create(
            std::vector<Endpoint> hostEndpoints, VSockFwdDev* device,
            goldfish::avd::AvdUniverse& universe) {
        auto proxy = std::make_unique<VSockProxyImpl>(Private(), std::move(hostEndpoints), device,
                                                      universe);
        if (absl::Status status = proxy->startServer(); !status.ok()) {
            return status;
        }
        return proxy;
    }

    VSockProxyImpl(Private, std::vector<Endpoint> hostEndpoints, VSockFwdDev* device,
                   goldfish::avd::AvdUniverse& universe)
            : mHostEndpoints(std::move(hostEndpoints))
            , mDevice(device)
            , mQemuLoop(universe.GetQemuEventLoop())
            , mClientLoop(goldfish::avd::globalEventLoop())
            , mGuestStatus(universe.GetGuestStatus()) {}

    const Endpoint& boundEndpoint() const { return mBoundEndpoint; }

    void close() {
        mConnectionAwaiter.reset();
        mClientLoop
                ->PostAndWait([this] {
                    if (mSocketServer) {
                        mSocketServer->Close();
                    }
                })
                .IgnoreError();
        // Invalidate the lifetime token on the QEMU event loop after closing
        // the server on mClientLoop and before deleting this object. Any
        // connection tasks already posted from mClientLoop to mQemuLoop will
        // observe an expired weak_ptr when they later run on mQemuLoop.
        mAlive.reset();
    }

  private:
    absl::Status startServer() {
        absl::Status status = mClientLoop->PostAndWait([this]() -> absl::Status {
            VLOG(1) << "Starting server on ["
                    << absl::StrJoin(mHostEndpoints, ", ",
                                     goldfish::vsock::ForwarderEndpointFormatter())
                    << "]";
            auto incoming_socket_connection =
                    [this, alive = std::weak_ptr<void>(mAlive)](
                            std::shared_ptr<goldfish::async::AsyncSocket> hostSocket) {
                        if (!mGuestConnected.load(std::memory_order_acquire)) {
                            VLOG(1) << "Rejecting connection on "
                                    << goldfish::vsock::FormatForwarderEndpoint(mBoundEndpoint)
                                    << ": guest port " << mDevice->guest_port << " is not ready";
                            return false;
                        }
                        auto hostToGuest = HostToGuestConnection::create(
                                std::move(hostSocket), goldfish::vsock::kGuestConnectTimeout);
                        // Capture a weak lifetime token because this task is posted
                        // from mClientLoop and may execute on mQemuLoop after close()
                        // and deletion of VSockProxyImpl on mQemuLoop.
                        mQemuLoop
                                .Post([this, clientLoop = mClientLoop, alive,
                                       hostToGuest = std::move(hostToGuest)] {
                                    if (alive.lock()) {
                                        incomingConnectionOnQemuThread(std::move(hostToGuest));
                                    } else {
                                        // VSockProxyImpl was closed before this task ran;
                                        // close the socket on mClientLoop to release mSelf.
                                        clientLoop
                                                ->Post([hostToGuest = std::move(hostToGuest)] {
                                                    hostToGuest->OnClose();
                                                })
                                                .IgnoreError();
                                    }
                                })
                                .IgnoreError();
                        return true;
                    };

            auto bound_server = goldfish::vsock::BindForwarderServer(
                    mSocketFactory, mClientLoop, mHostEndpoints, mDevice->guest_port,
                    incoming_socket_connection);
            if (!bound_server.ok()) {
                return bound_server.status();
            }
            mSocketServer = std::move(bound_server->server);
            mBoundEndpoint = bound_server->endpoint;
            return absl::OkStatus();
        });
        if (!status.ok()) {
            return status;
        }

        using namespace std::chrono_literals;
        // Guard both ConnectionAwaiter callbacks with mAlive in case an in-flight
        // vsock stream keeps ConnectionAwaiter alive past mConnectionAwaiter.reset().
        mConnectionAwaiter = ConnectionAwaiter::RetryUntilConnected(
                &mQemuLoop,
                [this, alive = std::weak_ptr<void>(mAlive)](auto plug) {
                    if (!alive.lock()) {
                        return SocketPtr{};
                    }
                    if (goldfish::vsock::ShouldProbeGuestPort(mDevice->wait_for_boot, [this] {
                            return mGuestStatus.IsBootCompleted();
                        })) {
                        return goldfish::vsock::Connect(mDevice->guest_port, plug);
                    }
                    return SocketPtr{};
                },
                [this, alive = std::weak_ptr<void>(mAlive)](SocketPtr /*sock*/) {
                    if (alive.lock()) {
                        vsockAliveOnQemuThread();
                    }
                },
                100ms);
        return absl::OkStatus();
    }

    void vsockAliveOnQemuThread() {
        mGuestConnected.store(true, std::memory_order_release);
        if (mDevice->on_connect) {
            mClientLoop
                    ->Post([device = mDevice] {
                        // Notify the world that we are available
                        device->on_connect(device);
                    })
                    .IgnoreError();
        }
    }

    bool incomingConnectionOnQemuThread(std::shared_ptr<HostToGuestConnection> hostToGuest) {
        if (hostToGuest->IsHostClosed()) {
            VLOG(1) << "Host socket closed before vsock connect; skipping.";
            return false;
        }
        auto weakHostSocket =
                std::weak_ptr<goldfish::async::AsyncSocket>(hostToGuest->getHostSocket());
        auto onFlowControlEvent = [weakHostSocket = std::move(weakHostSocket)](bool enableReading) {
            if (const auto hostSocket = weakHostSocket.lock()) {
                hostSocket->OnFlowControlEvent(enableReading);
            }
        };

        VLOG(1) << "Received an incoming connection socket connection!";
        auto adapter = HalPlugFactory::Connect(
                mDevice->guest_port, [hostToGuest] { return hostToGuest; }, mClientLoop, &mQemuLoop,
                std::move(onFlowControlEvent), mDevice->data_sniffer_factory);
        if (!adapter) {
            VLOG(1) << "Failed to connect vsock adapter for guest port " << mDevice->guest_port;
            mClientLoop->Post([hostToGuest = std::move(hostToGuest)] { hostToGuest->OnClose(); })
                    .IgnoreError();
            return false;
        }
        VLOG(1) << "Adapter registered: " << adapter;
        mClientLoop
                ->Post([hostToGuest = std::move(hostToGuest)] {
                    hostToGuest->OnConnectionEstablished();
                })
                .IgnoreError();
        return true;
    }

    /// The vsock device definition
    const std::vector<Endpoint> mHostEndpoints;
    Endpoint mBoundEndpoint;
    VSockFwdDev* mDevice;
    EventLoop& mQemuLoop;    // The main QEMU event loop
    EventLoop* mClientLoop;  // Client-side event loop for sockets
    const GuestStatus& mGuestStatus;
    LibuvAsyncSocketFactory mSocketFactory;
    std::atomic<bool> mGuestConnected{false};

    /// Lifetime token reset on mQemuLoop in close() to guard callbacks on
    /// mQemuLoop against use-after-free.
    std::shared_ptr<void> mAlive = std::make_shared<int>(0);

    /// The AsyncSocketServer used to listen for incoming connections.
    std::shared_ptr<goldfish::async::AsyncSocketServer> mSocketServer;

    /// Waiter that waits until the guest is connected.
    std::shared_ptr<ConnectionAwaiter> mConnectionAwaiter;
};
}  // namespace

// QEMU device configuration logic

static void vsock_fwd_realize(DeviceState* dev, Error** errp) {
    VSockFwdDev* vsock_fwd_device = VSOCK_FWD_DEV(dev);
    const std::string serverAddress = goldfish::vsock::BuildForwarderServerAddress(
            vsock_fwd_device->address, vsock_fwd_device->host_port);
    if (goldfish::vsock::IsUnixForwarderAddress(serverAddress) &&
        vsock_fwd_device->host_port != 0) {
        error_setg(errp,
                   "Invalid vsock port forwarder configuration: host_port (%d) cannot be set "
                   "when address is a Unix domain socket ('%s')",
                   vsock_fwd_device->host_port, serverAddress.c_str());
        return;
    }

    auto endpoints = ResolveForwarderEndpointsOrSetError(serverAddress, errp);
    if (!endpoints) {
        return;
    }

    auto proxy = VSockProxyImpl::Create(*std::move(endpoints), vsock_fwd_device,
                                        goldfish::avd::GetAvd());
    if (!proxy.ok()) {
        error_setg(errp, "%s", std::string(proxy.status().message()).c_str());
        return;
    }
    const Endpoint boundEndpoint = (*proxy)->boundEndpoint();
    vsock_fwd_device->forwarder_impl = proxy->release();
    add_deletable_object(OBJECT(dev));
    VLOG(VLOG_DBG) << "Realizing vsock forwarder: (address:host <-> guest) "
                   << goldfish::vsock::FormatForwarderEndpoint(boundEndpoint) << "<->"
                   << vsock_fwd_device->guest_port;
}

static void vsock_fwd_unrealize(DeviceState* dev) {
    VSockFwdDev* vsock_fwd_device = VSOCK_FWD_DEV(dev);

    VLOG(VLOG_DBG) << "Erasing vsock forwarder: (host <-> guest) "
                   << goldfish::vsock::BuildForwarderServerAddress(vsock_fwd_device->address,
                                                                   vsock_fwd_device->host_port)
                   << "<->" << vsock_fwd_device->guest_port;

    VSockProxyImpl* impl = static_cast<VSockProxyImpl*>(vsock_fwd_device->forwarder_impl);
    if (impl) {
        impl->close();
        delete impl;
        vsock_fwd_device->forwarder_impl = nullptr;
    }
}

static void vsock_fwd_set_host_port(Object* obj, Visitor* v, const char* name, void* opaque,
                                    Error** errp) {
    SetPortProperty(v, name, &VSOCK_FWD_DEV(obj)->host_port, errp);
}

static void vsock_fwd_set_guest_port(Object* obj, Visitor* v, const char* name, void* opaque,
                                     Error** errp) {
    SetPortProperty(v, name, &VSOCK_FWD_DEV(obj)->guest_port, errp);
}

static void vsock_fwd_set_address(Object* obj, const char* value, Error** errp) {
    if (value == nullptr || value[0] == '\0') {
        error_setg(errp, "Invalid vsock port forwarder address: value must not be empty");
        return;
    }
    auto endpoints = ResolveForwarderEndpointsOrSetError(value, errp);
    if (!endpoints) {
        return;
    }
    VSockFwdDev* vsock_fwd_device = VSOCK_FWD_DEV(obj);

    g_free(vsock_fwd_device->address);
    vsock_fwd_device->address = g_strdup(value);
}

static void vsock_fwd_set_wait_for_boot(Object* obj, bool value, Error** /*errp*/) {
    VSOCK_FWD_DEV(obj)->wait_for_boot = value;
}

static void vsock_fwd_instance_init(Object* obj) {
    VSOCK_FWD_DEV(obj)->wait_for_boot = true;
}

static void vsock_fwd_class_init(ObjectClass* oc, const void* data) {
    object_class_property_add(oc, "host_port", "int", NULL, vsock_fwd_set_host_port, NULL, NULL);
    object_class_property_set_description(oc, "host_port", "The host side port.");

    object_class_property_add(oc, "guest_port", "int", NULL, vsock_fwd_set_guest_port, NULL, NULL);
    object_class_property_set_description(
            oc, "guest_port",
            "The guest side port, incoming connections from the host will be "
            "forwarded to this port.");

    object_class_property_add_str(oc, "address", NULL, vsock_fwd_set_address);
    object_class_property_set_description(
            oc, "address",
            "The host endpoint to bind to: a hostname/IP (like localhost or 0.0.0.0) paired with "
            "host_port, or a unix:<path> socket address (unix:@<name> for Linux abstract sockets)");

    object_class_property_add_bool(oc, "wait_for_boot", NULL, vsock_fwd_set_wait_for_boot);
    object_class_property_set_description(
            oc, "wait_for_boot",
            "If true (default), delay probing the guest vsock port until boot completes.");

    DeviceClass* dc = DEVICE_CLASS(oc);
    dc->realize = vsock_fwd_realize;
    dc->unrealize = vsock_fwd_unrealize;
}

static const TypeInfo vsock_fwd_type_info = {
    .name = TYPE_VSOCK_FWD,
    .parent = TYPE_DEVICE,
    .instance_size = sizeof(VSockFwdDev),
    .instance_init = vsock_fwd_instance_init,
    .class_init = vsock_fwd_class_init,
};

void vsock_port_fwd_register_types(void) {
    type_register_static(&vsock_fwd_type_info);
}
