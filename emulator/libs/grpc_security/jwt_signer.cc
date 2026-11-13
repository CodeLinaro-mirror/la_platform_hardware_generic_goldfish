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
#include "android/emulation/control/jwt_signer.h"

#include <algorithm>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/strings/str_cat.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"

#include "nlohmann/json.hpp"
#include "tink/config/tink_config.h"
#include "tink/jwt/jwk_set_converter.h"
#include "tink/jwt/jwt_key_templates.h"
#include "tink/jwt/jwt_public_key_sign.h"
#include "tink/jwt/jwt_signature_config.h"
#include "tink/jwt/raw_jwt.h"
#include "tink/keyset_handle.h"

namespace android::emulation::control {

namespace tink = crypto::tink;
using json = nlohmann::json;

namespace {

constexpr std::string_view kRolesClaim = "roles";
constexpr absl::Duration kMaxRefreshMargin = absl::Minutes(1);

std::string SerializeRolesClaim(const std::vector<std::string>& roles) {
    json array = json::array();
    for (const auto& role : roles) {
        array.push_back(role);
    }
    return array.dump();
}

}  // namespace

JwtSigner::JwtSigner(std::unique_ptr<tink::KeysetHandle> private_handle,
                     std::unique_ptr<tink::JwtPublicKeySign> signer, std::string public_jwk_set,
                     std::string issuer, std::vector<std::string> roles, std::string roles_json,
                     absl::Duration ttl, absl::Clock& clock)
        : private_handle_(std::move(private_handle))
        , signer_(std::move(signer))
        , public_jwk_set_(std::move(public_jwk_set))
        , issuer_(std::move(issuer))
        , roles_(std::move(roles))
        , roles_json_(std::move(roles_json))
        , ttl_(ttl)
        , clock_(clock) {}

JwtSigner::~JwtSigner() = default;

absl::StatusOr<std::shared_ptr<JwtSigner>> JwtSigner::Create(std::string issuer,
                                                             std::vector<std::string> roles,
                                                             absl::Duration ttl,
                                                             absl::Clock& clock) {
    if (issuer.empty()) {
        return absl::InvalidArgumentError(
                "Failed to create JwtSigner because the issuer claim is empty. Provide a "
                "non-empty issuer string such as 'android-console'.");
    }
    if (ttl <= absl::ZeroDuration()) {
        return absl::InvalidArgumentError(absl::StrCat(
                "Failed to create JwtSigner for issuer '", issuer, "' because token TTL (",
                absl::FormatDuration(ttl), ") must be greater than 0s. Specify a positive TTL."));
    }

    if (auto status = tink::TinkConfig::Register(); !status.ok()) {
        return absl::InternalError(absl::StrCat(
                "Failed to initialize Tink configuration for JwtSigner: ", status.message(),
                ". Verify the Tink runtime dependencies are linked correctly."));
    }
    if (auto status = tink::JwtSignatureRegister(); !status.ok()) {
        return absl::InternalError(absl::StrCat(
                "Failed to register Tink JWT signature primitives for JwtSigner: ",
                status.message(), ". Verify the Tink JWT signature library is linked."));
    }

    auto private_handle = tink::KeysetHandle::GenerateNew(tink::JwtEs512Template());
    if (!private_handle.ok()) {
        return absl::InternalError(
                absl::StrCat("Failed to generate ephemeral ES512 keyset for issuer '", issuer,
                             "': ", private_handle.status().message(),
                             ". Check system entropy and Tink key template configuration."));
    }

    auto signer = (*private_handle)->GetPrimitive<tink::JwtPublicKeySign>();
    if (!signer.ok()) {
        return absl::InternalError(
                absl::StrCat("Failed to acquire JwtPublicKeySign primitive for issuer '", issuer,
                             "': ", signer.status().message(),
                             ". Verify Tink JWT signature primitives are registered."));
    }

    auto public_handle = (*private_handle)->GetPublicKeysetHandle();
    if (!public_handle.ok()) {
        return absl::InternalError(
                absl::StrCat("Failed to extract public keyset handle for issuer '", issuer,
                             "': ", public_handle.status().message(),
                             ". Verify the generated keyset supports public key extraction."));
    }

    auto jwk_set = tink::JwkSetFromPublicKeysetHandle(**public_handle);
    if (!jwk_set.ok()) {
        return absl::InternalError(
                absl::StrCat("Failed to serialize public JWK Set for issuer '", issuer,
                             "': ", jwk_set.status().message(),
                             ". Verify the public keyset can be converted to JWK format."));
    }

    std::string compact_jwk_set = *jwk_set;
    if (auto parsed = json::parse(compact_jwk_set, nullptr, /*allow_exceptions=*/false);
        !parsed.is_discarded()) {
        compact_jwk_set = parsed.dump();
    }

    std::string roles_json = SerializeRolesClaim(roles);
    return std::shared_ptr<JwtSigner>(new JwtSigner(
            *std::move(private_handle), *std::move(signer), std::move(compact_jwk_set),
            std::move(issuer), std::move(roles), std::move(roles_json), ttl, clock));
}

absl::StatusOr<std::string> JwtSigner::SignToken(std::string_view audience) const {
    const absl::Time now = clock_.TimeNow();
    auto builder =
            tink::RawJwtBuilder().SetIssuer(issuer_).SetIssuedAt(now).SetExpiration(now + ttl_);
    if (!audience.empty()) {
        builder.AddAudience(std::string(audience));
    }
    if (!roles_.empty()) {
        builder.AddJsonArrayClaim(kRolesClaim, roles_json_);
    }

    auto raw_jwt = builder.Build();
    if (!raw_jwt.ok()) {
        return absl::InternalError(absl::StrCat("Failed to build raw JWT for issuer '", issuer_,
                                                "': ", raw_jwt.status().message(),
                                                ". Check the configured issuer and claims."));
    }

    auto token = signer_->SignAndEncode(*raw_jwt);
    if (!token.ok()) {
        return absl::InternalError(absl::StrCat(
                "Failed to sign and encode JWT for issuer '", issuer_, "': ",
                token.status().message(), ". Verify the ephemeral ES512 signing key is valid."));
    }
    return *std::move(token);
}

absl::StatusOr<std::string> JwtSigner::GetBearerToken() const {
    const absl::MutexLock lock(&mutex_);
    const absl::Time now = clock_.TimeNow();
    if (!cached_token_.empty() && now < refresh_at_) {
        return cached_token_;
    }

    auto signed_token = SignToken();
    if (!signed_token.ok()) {
        return signed_token.status();
    }

    const absl::Duration refresh_margin = std::min(kMaxRefreshMargin, ttl_ / 2);
    cached_token_ = *std::move(signed_token);
    refresh_at_ = now + (ttl_ - refresh_margin);
    return cached_token_;
}

}  // namespace android::emulation::control
