// Copyright 2026 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "dns-proxy/doh_curl_client.h"

#include <sys/socket.h>

#include <string>
#include <vector>

#include <base/files/scoped_file.h>
#include <base/functional/callback_helpers.h>
#include <base/test/task_environment.h>
#include <base/time/time.h>
#include <curl/curl.h>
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

TEST_F(DoHCurlClientTest, SocketCallbackTransitionsClearOppositeWatcher) {
  int fds[2];
  ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, fds), 0);
  base::ScopedFD fd0(fds[0]);
  base::ScopedFD fd1(fds[1]);

  DoHCurlClient client(base::Seconds(5));

  // Transition OUT -> IN should drop the write watcher.
  client.HandleSocketActionForTesting(fd0.get(), CURL_POLL_OUT);
  EXPECT_FALSE(client.HasReadWatcherForTesting(fd0.get()));
  EXPECT_TRUE(client.HasWriteWatcherForTesting(fd0.get()));

  client.HandleSocketActionForTesting(fd0.get(), CURL_POLL_IN);
  EXPECT_TRUE(client.HasReadWatcherForTesting(fd0.get()));
  EXPECT_FALSE(client.HasWriteWatcherForTesting(fd0.get()));

  // Transition IN -> OUT should drop the read watcher.
  client.HandleSocketActionForTesting(fd0.get(), CURL_POLL_OUT);
  EXPECT_FALSE(client.HasReadWatcherForTesting(fd0.get()));
  EXPECT_TRUE(client.HasWriteWatcherForTesting(fd0.get()));

  // Transition INOUT -> IN should keep read and drop write.
  client.HandleSocketActionForTesting(fd0.get(), CURL_POLL_INOUT);
  EXPECT_TRUE(client.HasReadWatcherForTesting(fd0.get()));
  EXPECT_TRUE(client.HasWriteWatcherForTesting(fd0.get()));

  client.HandleSocketActionForTesting(fd0.get(), CURL_POLL_IN);
  EXPECT_TRUE(client.HasReadWatcherForTesting(fd0.get()));
  EXPECT_FALSE(client.HasWriteWatcherForTesting(fd0.get()));

  // Transition INOUT -> NONE should drop both watchers.
  client.HandleSocketActionForTesting(fd0.get(), CURL_POLL_INOUT);
  EXPECT_TRUE(client.HasReadWatcherForTesting(fd0.get()));
  EXPECT_TRUE(client.HasWriteWatcherForTesting(fd0.get()));

  client.HandleSocketActionForTesting(fd0.get(), CURL_POLL_NONE);
  EXPECT_FALSE(client.HasReadWatcherForTesting(fd0.get()));
  EXPECT_FALSE(client.HasWriteWatcherForTesting(fd0.get()));

  // Transition INOUT -> REMOVE should drop both watchers.
  client.HandleSocketActionForTesting(fd0.get(), CURL_POLL_INOUT);
  EXPECT_TRUE(client.HasReadWatcherForTesting(fd0.get()));
  EXPECT_TRUE(client.HasWriteWatcherForTesting(fd0.get()));

  client.HandleSocketActionForTesting(fd0.get(), CURL_POLL_REMOVE);
  EXPECT_FALSE(client.HasReadWatcherForTesting(fd0.get()));
  EXPECT_FALSE(client.HasWriteWatcherForTesting(fd0.get()));
}

}  // namespace
}  // namespace dns_proxy
