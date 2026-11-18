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

#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "absl/base/thread_annotations.h"
#include "absl/status/statusor.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/clock_interface.h"
#include "absl/time/time.h"

namespace crypto::tink {
class JwtPublicKeySign;
class KeysetHandle;
}  // namespace crypto::tink

namespace android::emulation::control {

/**
 * @brief Generates an ephemeral in-memory ES512 keypair and signs local JWTs.
 *
 * Used by the emulator launcher and Telnet console to inject a unique public
 * JWK into QEMU's gRPC server at startup while keeping the private key strictly
 * in process memory to mint short-lived Bearer tokens for V1 and V2 RPCs.
 */
class JwtSigner {
  public:
    ~JwtSigner();

    static constexpr std::string_view kDefaultConsoleIssuer = "android-console";
    static constexpr absl::Duration kDefaultTokenTtl = absl::Minutes(15);

    static std::vector<std::string> DefaultConsoleRoles() {
        return {
            "aemu.role.read",
            "aemu.role.controller",
            "aemu.role.snapshot",
            "aemu.role.admin",
        };
    }

    /**
     * @brief Creates a new JwtSigner with a freshly generated in-memory ES512 keypair.
     *
     * @param issuer The JWT `iss` claim (defaults to `"android-console"`).
     * @param roles The V2 RBAC roles encoded in the JWT `"roles"` JSON array claim.
     * @param ttl Token validity duration (must be positive; defaults to 15 minutes).
     * @param clock Clock source used for token timestamps and cache refresh checks.
     */
    static absl::StatusOr<std::shared_ptr<JwtSigner>> Create(
            std::string issuer = std::string(kDefaultConsoleIssuer),
            std::vector<std::string> roles = DefaultConsoleRoles(),
            absl::Duration ttl = kDefaultTokenTtl,
            absl::Clock& clock = absl::Clock::GetRealClock());

    /**
     * @brief Returns the public keyset serialized as a compact JWK Set JSON string.
     */
    const std::string& PublicJwkSet() const { return public_jwk_set_; }

    const std::string& Issuer() const { return issuer_; }
    const std::vector<std::string>& Roles() const { return roles_; }
    absl::Duration Ttl() const { return ttl_; }

    /**
     * @brief Mints and signs a fresh compact JWT string.
     *
     * @param audience Optional `aud` claim to include in the signed token.
     */
    absl::StatusOr<std::string> SignToken(std::string_view audience = "") const;

    /**
     * @brief Returns a valid signed JWT string, reusing a cached token until
     *        shortly before expiration.
     */
    absl::StatusOr<std::string> GetBearerToken() const;

  private:
    JwtSigner(std::unique_ptr<crypto::tink::KeysetHandle> private_handle,
              std::unique_ptr<crypto::tink::JwtPublicKeySign> signer, std::string public_jwk_set,
              std::string issuer, std::vector<std::string> roles, std::string roles_json,
              absl::Duration ttl, absl::Clock& clock);

    std::unique_ptr<crypto::tink::KeysetHandle> private_handle_;
    std::unique_ptr<crypto::tink::JwtPublicKeySign> signer_;
    std::string public_jwk_set_;
    std::string issuer_;
    std::vector<std::string> roles_;
    std::string roles_json_;
    absl::Duration ttl_;
    absl::Clock& clock_;

    mutable absl::Mutex mutex_;
    mutable std::string cached_token_ ABSL_GUARDED_BY(mutex_);
    mutable absl::Time refresh_at_ ABSL_GUARDED_BY(mutex_) = absl::InfinitePast();
};

}  // namespace android::emulation::control
