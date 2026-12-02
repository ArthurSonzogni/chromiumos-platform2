// Copyright 2024 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef PATCHPANEL_NOOP_SYSTEM_H_
#define PATCHPANEL_NOOP_SYSTEM_H_

#include <stdint.h>

#include <memory>
#include <optional>

#include <chromeos/net-base/socket.h>

#include "patchpanel/system.h"

namespace patchpanel {

// Stub the System class that all the methods do nothing and always succeeds.
class NoopSystem : public System {
 public:
  class NoopScopedNS : public ScopedNS {};

  NoopSystem() = default;
  NoopSystem(const NoopSystem&) = delete;
  NoopSystem& operator=(const NoopSystem&) = delete;
  ~NoopSystem() override = default;

  bool SysNetSet(SysNet target,
                 std::string_view content,
                 std::string_view iface) override {
    return true;
  }

  int Ioctl(int fd, ioctl_req_t request, const char* argp) override {
    return 0;
  }
  int Ioctl(int fd, ioctl_req_t request, uint64_t arg) override { return 0; }
  int Ioctl(int fd, ioctl_req_t request, struct ifreq* ifr) override {
    return 0;
  }
  int Ioctl(int fd, ioctl_req_t request, struct rtentry* route) override {
    return 0;
  }
  int Ioctl(int fd, ioctl_req_t request, struct in6_rtmsg* route) override {
    return 0;
  }

  std::unique_ptr<net_base::Socket> CreateNetlink(
      int netlink_family,
      uint32_t netlink_groups_mask,
      std::optional<int> receive_buffer_size = std::nullopt) override {
    return nullptr;
  }

  std::unique_ptr<ScopedNS> EnterNetworkNS(pid_t pid) override {
    return std::make_unique<NoopScopedNS>();
  }
  std::unique_ptr<ScopedNS> EnterNetworkNS(
      std::string_view netns_name) override {
    return std::make_unique<NoopScopedNS>();
  }

  bool IsDevModeEnabled() const override { return false; }
};

}  // namespace patchpanel

#endif  // PATCHPANEL_NOOP_SYSTEM_H_
