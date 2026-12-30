// uvpp - PLAN-PROTOBUF §7.3 value-message caps: the two that need pcdn messages.
//
//   2b. 64 KiB string per field  -> UV_EMSGSIZE (DeployBlockRequest::auth_context)
//   3.  4096 repeated items      -> UV_E2BIG    (HeatReport::deltas)
//
// Lives under tests/unit/pcdn/ so the proto module stays free of pcdn includes
// (check_layers.py). Built only when UVPP_PROTOBUF && UVPP_WIRE_PROTOBUF.
//
// SPDX-License-Identifier: MIT

#include <uvpp/pcdn.h>
#include <uvpp/pcdn/resource/deploy_wire_proto.h>
#include <uvpp/pcdn/resource/heat_wire_proto.h>

#include <string>

#include "test_framework.h"

namespace {

using uvpp::IsError;

}  // namespace

UVPP_TEST(pcdn_proto_limits, string_cap_64kib_deploy) {
  namespace resource = uvpp::pcdn::resource;
  resource::DeployBlockRequest request;
  request.source_url = "https://cdn.example.com/a.bin";
  request.file_id_sha256.fill(1);  // 非零摘要：让校验走到长度检查而不是先回 UV_EINVAL
  request.total_size = resource::kBlockSize;
  request.deploy_task_id = "task-1";
  request.auth_context = std::string((64u << 10) + 1, 'a');
  CHECK_TRUE(IsError(resource::EncodeDeployRequestProto(request), UV_EMSGSIZE));
}

UVPP_TEST(pcdn_proto_limits, repeated_cap_4096) {
  namespace heatns = uvpp::pcdn::heat;
  heatns::HeatReport report;
  report.node_id = "node-a";
  report.deltas.resize(4097);
  for (auto& d : report.deltas) {
    d.key = heatns::HeatKey::File(uvpp::pcdn::resource::Digest{});
    d.hits = 1;
  }
  // 全零摘要的 file 键本身非法：先确认条数上限先被命中（E2BIG 先于键校验）——
  // EncodeHeatReport 在编码前先检查 deltas.size() > kMaxDeltas。
  CHECK_TRUE(IsError(heatns::EncodeHeatReport(report), UV_E2BIG));
}
