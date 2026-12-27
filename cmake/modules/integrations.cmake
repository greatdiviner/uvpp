# cmake/modules/integrations.cmake — uvpp integrations 模块（可选外部服务适配层）源码清单。
#
# 仅在 UVPP_INTEGRATIONS=ON 时编译。S3/ES/Consul/Prometheus 客户端源码在 X4/X5
# 落地时追加到 UVPP_INTEGRATIONS_SOURCES，不另起模块文件。

set(UVPP_INTEGRATIONS_SOURCES
  src/integrations/pb.cc
  src/integrations/snappy.cc
  src/integrations/json_scan.cc
  src/integrations/sigv4.cc
  src/integrations/s3_client.cc
  src/integrations/es_client.cc
  src/integrations/consul_client.cc
  src/integrations/prom_remote_write.cc
)
