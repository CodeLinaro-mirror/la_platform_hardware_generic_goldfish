// Copyright (C) 2025 The Android Open Source Project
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

#include "android/emulation/control/grpc_channel_factory.h"

#include <grpcpp/grpcpp.h>

#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

#include "absl/log/log.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"

#include "android/emulation/control/basic_token_auth.h"
#include "android/emulation/control/jwt_signer.h"

namespace android::emulation::control {

namespace {
// A plugin that inserts a set of headers and optional dynamically signed JWTs.
class HeaderInjector : public grpc::MetadataCredentialsPlugin {
  public:
    explicit HeaderInjector(std::unordered_map<std::string, std::string> headers,
                            std::shared_ptr<const JwtSigner> jwt_signer = nullptr)
            : headers_(std::move(headers)), jwt_signer_(std::move(jwt_signer)) {}
    ~HeaderInjector() override = default;

    grpc::Status GetMetadata(grpc::string_ref service_url, grpc::string_ref method_name,
                             const grpc::AuthContext& /*channel_auth_context*/,
                             std::multimap<grpc::string, grpc::string>* metadata) override {
        for (const auto& v : headers_) {
            metadata->insert(std::make_pair(v.first, v.second));
        }
        if (jwt_signer_) {
            if (auto token = jwt_signer_->GetBearerToken(); token.ok()) {
                metadata->insert(std::make_pair(BasicTokenAuth::kDefaultHeader,
                                                absl::StrCat("Bearer ", *token)));
            } else {
                LOG(WARNING) << "Failed to mint Bearer JWT for issuer '" << jwt_signer_->Issuer()
                             << "' on RPC '"
                             << std::string_view(service_url.data(), service_url.size()) << "/"
                             << std::string_view(method_name.data(), method_name.size())
                             << "': " << token.status()
                             << ". Proceeding without an 'authorization' header so the server can "
                                "enforce its authentication policy.";
            }
        }
        return grpc::Status::OK;
    }

  private:
    std::unordered_map<std::string, std::string> headers_;
    std::shared_ptr<const JwtSigner> jwt_signer_;
};

}  // namespace

GrpcChannelFactory::GrpcChannelFactory(Endpoint endpoint, InterceptorFactories interceptors,
                                       std::shared_ptr<const JwtSigner> jwt_signer)
        : endpoint_(std::move(endpoint))
        , interceptors_(std::move(interceptors))
        , jwt_signer_(std::move(jwt_signer)) {}

std::shared_ptr<grpc::CallCredentials> GrpcChannelFactory::Credentials() const {
    if (credentials_) {
        return credentials_;
    }

    if (!endpoint_.required_headers().empty() || jwt_signer_ != nullptr) {
        std::unordered_map<std::string, std::string> map;
        for (const auto& header : endpoint_.required_headers()) {
            if (jwt_signer_ != nullptr && header.key() == BasicTokenAuth::kDefaultHeader) {
                continue;
            }
            map[header.key()] = header.value();
        }
        credentials_ = grpc::MetadataCredentialsFromPlugin(
                std::make_unique<HeaderInjector>(std::move(map), jwt_signer_));
    }
    return credentials_;
}

std::shared_ptr<grpc::Channel> GrpcChannelFactory::CreateChannel() {
    auto address = endpoint_.target();
    std::shared_ptr<grpc::ChannelCredentials> channel_creds;

    const std::string ca_pem = endpoint_.tls_credentials().pem_root_certs();
    const std::string key_pem = endpoint_.tls_credentials().pem_private_key();
    const std::string cer_pem = endpoint_.tls_credentials().pem_cert_chain();

    if (!ca_pem.empty() || !key_pem.empty() || !cer_pem.empty()) {
        grpc::SslCredentialsOptions ssl_opts;
        ssl_opts.pem_root_certs = ca_pem;
        ssl_opts.pem_private_key = key_pem;
        ssl_opts.pem_cert_chain = cer_pem;
        channel_creds = grpc::SslCredentials(ssl_opts);
    } else if (absl::StartsWith(address, "127.0.0.1") || absl::StartsWith(address, "localhost")) {
        channel_creds = ::grpc::experimental::LocalCredentials(LOCAL_TCP);
    } else {
        LOG(ERROR) << "Insecure gRPC connections are not supported for non-local target '"
                   << address
                   << "'. Configure TLS credentials (pem_root_certs, pem_private_key, and "
                      "pem_cert_chain) or use a localhost/127.0.0.1 target.";
        return nullptr;
    }

    auto creds = Credentials();
    if (creds) {
        channel_creds = grpc::CompositeChannelCredentials(channel_creds, creds);
    }

    grpc::ChannelArguments max_size;
    max_size.SetMaxReceiveMessageSize(-1);
    return grpc::experimental::CreateCustomChannelWithInterceptors(address, channel_creds, max_size,
                                                                   std::move(interceptors_));
}

}  // namespace android::emulation::control
