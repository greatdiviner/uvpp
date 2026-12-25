// Resolve a few names in parallel and print what came back.
//
// SPDX-License-Identifier: MIT

#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

#include <uvpp/uvpp.h>

int main(int argc, char** argv) {
  auto loop = uvpp::Loop::Create();
  auto resolver = loop->MakeResolver();

  std::printf("resolver backend: %s\n", uvpp::ResolveKindName(resolver->kind()));

  std::vector<std::string> hosts;
  if (argc > 1) {
    for (int i = 1; i < argc; ++i) {
      hosts.emplace_back(argv[i]);
    }
  } else {
    hosts = {"localhost", "example.com", "1.1.1.1"};
  }

  auto remaining = std::make_shared<int>(0);

  for (const std::string& host : hosts) {
    uvpp::ResolveOptions options;
    options.service = "443";
    auto request = resolver->Resolve(host, options,
                                     [host, remaining, loop](int status,
                                                             std::vector<uvpp::Address> addresses) {
                                       if (status != 0) {
                                         std::printf("%-16s failed: %s\n", host.c_str(),
                                                     uvpp::StrError(status).c_str());
                                       } else {
                                         std::printf("%-16s %zu address(es)\n", host.c_str(),
                                                     addresses.size());
                                         for (const uvpp::Address& address : addresses) {
                                           std::printf("    %s\n", address.ToString().c_str());
                                         }
                                       }
                                       if (--*remaining == 0) {
                                         loop->Stop();
                                       }
                                     });
    if (request != nullptr) {
      ++*remaining;
    }
  }

  if (*remaining == 0) {
    std::printf("nothing to resolve\n");
    return 1;
  }

  loop->Run();
  return 0;
}
