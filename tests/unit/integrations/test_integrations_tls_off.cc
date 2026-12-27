// TLS-off contract: with UVPP_TLS=OFF every client that is handed an
// `https://` endpoint must refuse at Create() with UV_ENOTSUP rather than
// silently downgrading to plaintext. Compiled only when `NOT UVPP_TLS`
// (see CMakeLists.txt), so the check observes the real build configuration.
//
// SPDX-License-Identifier: MIT

#include <memory>
#include <string>

#include <uvpp/integrations/consul_client.h>
#include <uvpp/integrations/es_client.h>
#include <uvpp/integrations/prom_remote_write.h>
#include <uvpp/integrations/s3_client.h>
#include <uvpp/uvpp.h>

#include "client_fixture.h"
#include "test_framework.h"
#include "test_support.h"

#if defined(UVPP_HAS_DNS) && !defined(UVPP_HAS_TLS)

namespace {

using uvpp::integrations::ConsulClient;
using uvpp::integrations::ConsulOptions;
using uvpp::integrations::EsClient;
using uvpp::integrations::EsOptions;
using uvpp::integrations::PromWriteOptions;
using uvpp::integrations::PromWriter;
using uvpp::integrations::S3Client;
using uvpp::integrations::S3Options;
using uvpp::integrations::sigv4::Credentials;

}  // namespace

UVPP_TEST(integrations_tls_off, https_endpoints_fail_create_with_enotsup) {
  uvpp_itest::LoopThreadHolder holder;
  auto http = uvpp_itest::MakeHttpClient(holder.thread);
  CHECK_TRUE(http != nullptr);

  S3Options s3;
  s3.endpoint = "https://s3.us-east-1.amazonaws.com";
  s3.bucket = "bucket";
  s3.cred = Credentials{"AKIDEXAMPLE", "secret", ""};
  CHECK_EQ(S3Client::Create(http, s3).error(), static_cast<int>(UV_ENOTSUP));
  s3.endpoint = "http://127.0.0.1:9000";
  CHECK_TRUE(S3Client::Create(http, s3).has_value());

  EsOptions es;
  es.base_url = "https://es.example:9200";
  CHECK_EQ(EsClient::Create(http, es).error(), static_cast<int>(UV_ENOTSUP));
  es.base_url = "http://127.0.0.1:9200";
  CHECK_TRUE(EsClient::Create(http, es).has_value());

  ConsulOptions consul;
  consul.base_url = "https://consul.example:8500";
  CHECK_EQ(ConsulClient::Create(http, consul).error(), static_cast<int>(UV_ENOTSUP));
  consul.base_url = "http://127.0.0.1:8500";
  CHECK_TRUE(ConsulClient::Create(http, consul).has_value());

  PromWriteOptions prom;
  prom.url = "https://prom.example:9090/api/v1/write";
  CHECK_EQ(PromWriter::Create(http, prom).error(), static_cast<int>(UV_ENOTSUP));
  prom.url = "http://127.0.0.1:9090/api/v1/write";
  CHECK_TRUE(PromWriter::Create(http, prom).has_value());
}

#endif  // UVPP_HAS_DNS && !UVPP_HAS_TLS