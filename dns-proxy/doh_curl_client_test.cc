// Copyright 2026 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "dns-proxy/doh_curl_client.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <memory>
#include <string>
#include <vector>

#include <base/files/file_descriptor_watcher_posix.h>
#include <base/files/scoped_file.h>
#include <base/functional/bind.h>
#include <base/functional/callback_helpers.h>
#include <base/run_loop.h>
#include <base/strings/stringprintf.h>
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

TEST_F(DoHCurlClientTest, DestructorClearsWatchersBeforeClosingCurlSockets) {
  // Bind a local TCP listener so libcurl opens a real connected socket on
  // loopback without any external network dependency.
  base::ScopedFD listen_fd(
      socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
  ASSERT_TRUE(listen_fd.is_valid());

  struct sockaddr_in addr = {};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  ASSERT_EQ(bind(listen_fd.get(), reinterpret_cast<struct sockaddr*>(&addr),
                 sizeof(addr)),
            0);
  socklen_t addr_len = sizeof(addr);
  ASSERT_EQ(getsockname(listen_fd.get(),
                        reinterpret_cast<struct sockaddr*>(&addr), &addr_len),
            0);
  ASSERT_EQ(listen(listen_fd.get(), 1), 0);

  // Also register a watcher on a separate socketpair FD to ensure watchers that
  // libcurl does not explicitly CURL_POLL_REMOVE during curl_multi_cleanup are
  // still torn down before curl closes any sockets.
  int pair_fds[2];
  ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, pair_fds), 0);
  base::ScopedFD pair_fd0(pair_fds[0]);
  base::ScopedFD pair_fd1(pair_fds[1]);

  struct CloseSocketObserver {
    DoHCurlClient* client = nullptr;
    bool closed = false;
    bool had_watchers_at_close = false;
  };
  auto close_cb = [](void* clientp, curl_socket_t item) -> int {
    auto* obs = static_cast<CloseSocketObserver*>(clientp);
    obs->closed = true;
    obs->had_watchers_at_close |= obs->client->HasAnyWatchersForTesting();
    return close(item);
  };

  // Declare `observer` and `easy` before `client` so that on both normal
  // completion and early ASSERT failure, `client` (and its curl multi handle)
  // is destroyed before `easy` and `observer`.
  CloseSocketObserver observer;
  std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> easy(nullptr,
                                                           &curl_easy_cleanup);
  auto client = std::make_unique<DoHCurlClient>(base::Seconds(5));
  observer.client = client.get();
  client->HandleSocketActionForTesting(pair_fd0.get(), CURL_POLL_IN);
  ASSERT_TRUE(client->HasAnyWatchersForTesting());

  easy.reset(curl_easy_init());
  ASSERT_NE(easy, nullptr);
  const std::string url =
      base::StringPrintf("http://127.0.0.1:%u/dns-query", ntohs(addr.sin_port));
  curl_easy_setopt(easy.get(), CURLOPT_URL, url.c_str());
  curl_easy_setopt(easy.get(), CURLOPT_CLOSESOCKETFUNCTION, +close_cb);
  curl_easy_setopt(easy.get(), CURLOPT_CLOSESOCKETDATA, &observer);
  ASSERT_EQ(
      curl_multi_add_handle(client->GetMultiHandleForTesting(), easy.get()),
      CURLM_OK);

  // Drive the message loop until the loopback listener accepts curl's socket.
  base::ScopedFD accepted_fd;
  base::RunLoop run_loop;
  auto accept_watcher = base::FileDescriptorWatcher::WatchReadable(
      listen_fd.get(),
      base::BindRepeating(
          [](int fd, base::ScopedFD* out_fd, base::RepeatingClosure quit_cb) {
            out_fd->reset(accept(fd, nullptr, nullptr));
            if (out_fd->is_valid()) {
              quit_cb.Run();
            }
          },
          listen_fd.get(), &accepted_fd, run_loop.QuitClosure()));
  task_environment_.GetMainThreadTaskRunner()->PostDelayedTask(
      FROM_HERE, run_loop.QuitClosure(), base::Seconds(2));
  run_loop.Run();
  accept_watcher.reset();
  ASSERT_TRUE(accepted_fd.is_valid());

  // Destroying DoHCurlClient must clear all FD watchers before
  // curl_multi_cleanup closes the socket.
  client.reset();
  EXPECT_TRUE(observer.closed);
  EXPECT_FALSE(observer.had_watchers_at_close);
}

}  // namespace
}  // namespace dns_proxy
