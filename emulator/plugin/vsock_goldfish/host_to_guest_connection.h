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

#include <atomic>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/strings/str_format.h"
#include "absl/time/time.h"

#include "goldfish/async/async_socket.h"
#include "goldfish/async/event_loop.h"
#include "goldfish/devices/internal/hal_plug.h"

namespace goldfish::vsock {

/// How long a forwarded host connection waits for the guest to accept the
/// vsock connection (OP_RESPONSE or OP_RST) before it is closed.
///
/// A guest is expected to answer within milliseconds, but an OP_REQUEST can
/// be lost while the guest reboots: the old kernel may never process it, and
/// a Linux guest that is probing its vsock driver drops the OP_RST it would
/// send for a port nobody listens on yet. Linux applies a similar
/// (2 second) timeout to its own vsock connect().
inline constexpr absl::Duration kGuestConnectTimeout = absl::Seconds(5);

/// Forwards one accepted host socket to a guest vsock port.
///
/// @note All calls run on the event loop of the host socket (the client loop),
///       nothing runs on the QEMU event loop.
class HostToGuestConnection : public goldfish::devices::HalPlug,
                              public std::enable_shared_from_this<HostToGuestConnection> {
    struct Private {};

  public:
    HostToGuestConnection(Private, std::shared_ptr<goldfish::async::AsyncSocket> hostSocket,
                          absl::Duration guestConnectTimeout)
            : mHostSocket(std::move(hostSocket)), mGuestConnectTimeout(guestConnectTimeout) {
        DCHECK(mHostSocket->GetLoop()->IsOnLoopThread() &&
               "The constructor should run on the event loop of the sockets.");
    }

    ~HostToGuestConnection() override { VLOG(1) << "Completed HostToGuestConnection."; }

    /// Creates a connection that keeps itself alive until the host socket
    /// closes.
    ///
    /// Call `OnConnectionEstablished()` on the host socket's event loop after
    /// `HalPlugFactory::Connect()` finishes `EstablishConnection()` on the QEMU
    /// loop to arm the guest-connect timeout (or close the vsock stream if the
    /// host socket already closed).
    ///
    /// @param hostSocket The accepted host socket; must be on its own loop.
    /// @param guestConnectTimeout If the guest has not accepted the vsock
    ///        connection within this time after the vsock socket is
    ///        established, both sides are closed so the host peer (e.g. the
    ///        adb server) sees EOF and can reconnect, instead of waiting
    ///        forever on a connected but dead socket.
    /// @return The new connection.
    static std::shared_ptr<HostToGuestConnection> create(
            std::shared_ptr<goldfish::async::AsyncSocket> hostSocket,
            absl::Duration guestConnectTimeout) {
        auto connection = std::make_shared<HostToGuestConnection>(Private(), std::move(hostSocket),
                                                                  guestConnectTimeout);
        connection->mSelf = connection->shared_from_this();
        connection->mHostSocket->SetOnReadCallbackNoFlowControl(
                [pThis = connection.get()](std::string_view data, absl::Status status) {
                    pThis->onSocketReadCallback(data, status);
                });
        connection->mHostSocket->SetOnCloseCallback(
                [pThis = connection.get()]() { pThis->onSocketCloseCallback(); });
        return connection;
    }

    /// Marks the underlying vsock `HalSocket` as established and arms the
    /// guest-connect timeout if the connection is still pending.
    ///
    /// Must be called on the host socket's event loop after
    /// `HalPlugFactory::Connect()` completes `EstablishConnection()` on the
    /// QEMU loop, so that reading `Socket()` happens-after writing
    /// `HalPlug::socket_`. If the host socket already closed before this runs,
    /// closes the vsock stream immediately instead of arming the timer.
    void OnConnectionEstablished() {
        DCHECK(mHostSocket->GetLoop()->IsOnLoopThread());
        mVsockEstablished = true;
        if (mGuestClosed) {
            return;
        }
        if (IsHostClosed()) {
            Socket()->Close();
            return;
        }
        if (mGuestConnected) {
            return;
        }
        goldfish::async::EventLoop* loop = mHostSocket->GetLoop();
        mGuestConnectTimer = loop->ScheduleDelayed(
                [loop, weak = weak_from_this(), timeout = mGuestConnectTimeout] {
                    // Act from a separate task: closing the sockets cancels
                    // mGuestConnectTimer, which must not happen while this
                    // timer task is still running.
                    loop->Post([weak, timeout] {
                            if (auto self = weak.lock()) {
                                self->onGuestConnectTimeout(timeout);
                            }
                        }).IgnoreError();
                },
                mGuestConnectTimeout);
    }

    void onSocketReadCallback(std::string_view data, absl::Status status) {
        if (!status.ok()) {
            LOG(WARNING) << "Host (" << *mHostSocket << ") read failure, due to: " << status;
            if (mVsockEstablished) {
                Socket()->Close();
            } else {
                mHostSocket->Close();
            }
            return;
        }

        if (mGuestConnected) {
            VLOG(2) << "Host (" << *mHostSocket << ") forwarding: (" << data.size() << ") " << data;
            Socket()->Send(data);
        } else {
            VLOG(2) << "Host (" << *mHostSocket << ") storing: (" << data.size() << ") " << data;
            mHostBuffer.append(data);
        }
    }

    void onSocketCloseCallback() {
        VLOG(1) << "Host (" << *mHostSocket
                << ") closed, closing vsock, ref: " << mSelf.use_count();
        mHostClosed.store(true, std::memory_order_release);
        mGuestConnectTimer.reset();
        if (mVsockEstablished) {
            Socket()->Close();
        }

        // Okay, we are ready to be deleted.
        mSelf.reset();
    }

    bool IsHostClosed() const { return mHostClosed.load(std::memory_order_acquire); }

    void OnConnect() override {
        mVsockEstablished = true;
        mGuestConnectTimer.reset();
        if (mHostClosed.load(std::memory_order_acquire)) {
            Socket()->Close();
            return;
        }
        VLOG(1) << "Guest (vsock) connected";
        mGuestConnected = true;
        if (!mHostBuffer.empty()) {
            /// @note we are on the client loop, so no-one is touching mHostBuffer.
            VLOG(1) << "Guest (vsock) receiving initial data: (" << mHostBuffer.size()
                    << ") :" << mHostBuffer;
            Socket()->Send(mHostBuffer);
            mHostBuffer.clear();
        }
    }

    void OnReceive(std::string_view data) override {
        VLOG(2) << "Guest (vsock) forwarding: " << data << " to: " << *mHostSocket;
        if (!mHostSocket->Send(data.data(), data.size()).ok()) {
            Socket()->Close();
        }
    }

    void OnClose() override {
        VLOG(1) << "Guest (vsock) closed, closing: " << *mHostSocket;
        mGuestClosed = true;
        mGuestConnectTimer.reset();
        mHostSocket->Close();
    }

    const std::shared_ptr<goldfish::async::AsyncSocket> getHostSocket() const {
        return mHostSocket;
    }

  protected:
    void AbslStringifyImpl(absl::FormatSink& s) const override {
        absl::Format(&s, "[HostToGuestConnection guest:%v, host:%v]", *Socket(), *mHostSocket);
    }

  private:
    void onGuestConnectTimeout(absl::Duration timeout) {
        if (mGuestConnected || IsHostClosed()) {
            return;
        }
        LOG(WARNING) << "Closing host connection " << *mHostSocket
                     << ": the guest did not accept the vsock connection within " << timeout
                     << " (guest rebooting or not listening); the host peer can reconnect.";
        // Drop the vsock stream (it may still be waiting for the guest), then
        // close the host side so the peer stops waiting on a dead connection.
        Socket()->Close();
        mHostSocket->Close();
    }

    std::shared_ptr<goldfish::async::AsyncSocket> mHostSocket;
    std::shared_ptr<HostToGuestConnection> mSelf;
    absl::Duration mGuestConnectTimeout;
    goldfish::async::EventLoop::ScopedTimer mGuestConnectTimer;
    std::string mHostBuffer;
    std::atomic<bool> mHostClosed{false};
    bool mVsockEstablished{false};
    bool mGuestConnected{false};
    bool mGuestClosed{false};
};

}  // namespace goldfish::vsock
