// Copyright 2026 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "dns-proxy/doh_curl_client.h"

#include <string>
#include <vector>

#include <base/functional/callback_helpers.h>
#include <base/test/task_environment.h>
#include <base/time/time.h>
#include <gtest/gtest.h>

namespace dns_proxy {
namespace {

class DoHCurlClientTest : public ::testing::Test {
 protected:
  base::test::TaskEnvironment task_environment_{
      base::test::TaskEnvironment::MainThreadType::IO};
};

// Verifies that DoHCurlClient::Resolve configures curl successfully (including
// CURLOPT_INTERFACE and CURLOPT_DNS_INTERFACE) when an interface name and an
// IPv6 link-local DNS server are provided.
TEST_F(DoHCurlClientTest, ResolveWithInterfaceAndLinkLocalDNS) {
  DoHCurlClient client(base::Seconds(5));
  const char kQuery[] = {0x00, 0x01};
  EXPECT_TRUE(client.Resolve(kQuery, base::DoNothing(), {"fe80::1"},
                             "https://dns.google/dns-query", "wlan0"));
}

TEST_F(DoHCurlClientTest, ResolveWithoutInterface) {
  DoHCurlClient client(base::Seconds(5));
  const char kQuery[] = {0x00, 0x01};
  EXPECT_TRUE(client.Resolve(kQuery, base::DoNothing(), {"8.8.8.8"},
                             "https://dns.google/dns-query", ""));
}

}  // namespace
}  // namespace dns_proxy
