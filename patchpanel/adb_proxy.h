// Copyright 2019 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef PATCHPANEL_ADB_PROXY_H_
#define PATCHPANEL_ADB_PROXY_H_

#include <cstdint>
#include <deque>
#include <memory>
#include <optional>

#include <base/files/scoped_file.h>
#include <base/memory/scoped_refptr.h>
#include <base/memory/weak_ptr.h>
#include <brillo/daemons/dbus_daemon.h>
#include <chromeos/net-base/socket.h>
#include <chromeos/net-base/socket_forwarder.h>
#include <dbus/bus.h>

#include "patchpanel/ipc.h"
#include "patchpanel/message_dispatcher.h"

namespace patchpanel {

// Running the proxy on port 5555 will cause ADBD to see it as an Android
// emulator rather than an attached device. This means, whenever host ADBD
// server runs a device named "emulator-5554" will show up.
// Connections to ARC via ADB (including by Tast) should now be done by
// starting ADB server (e.g. 'adb devices') instead of
// 'adb connect 127.0.0.1:5555' to avoid seeing multiple devices.
constexpr uint16_t kAdbProxyTcpListenPort = 5555;

// Subprocess for proxying ADB traffic.
class AdbProxy : public brillo::DBusDaemon {
 public:
  explicit AdbProxy(base::ScopedFD control_fd);
  AdbProxy(const AdbProxy&) = delete;
  AdbProxy& operator=(const AdbProxy&) = delete;

  ~AdbProxy() override;

  static std::unique_ptr<AdbProxy> CreateForTesting(
      base::ScopedFD control_fd,
      scoped_refptr<dbus::Bus> bus,
      uint16_t listen_port,
      bool dev_mode_enabled);

  void OnGuestMessageForTesting(const SubprocessMessage& msg) {
    OnGuestMessage(msg);
  }
  bool IsListeningForTesting() const { return src_ != nullptr; }

 protected:
  int OnInit() override;

  void OnParentProcessExit();
  void OnGuestMessage(const SubprocessMessage& msg);

 private:
  AdbProxy(base::ScopedFD control_fd,
           uint16_t listen_port,
           bool dev_mode_enabled);

  void Reset();
  void OnFileCanReadWithoutBlocking();

  // Attempts to establish a connection to ADB at well-known destinations.
  std::unique_ptr<net_base::Socket> Connect() const;

  // Start listening for ADB connection. Only listen when ARC guest is started
  // and either Chrome OS is in developer mode or ADB sideloading is turned on.
  void Listen();

  // Queries SessionManagerInterface.QueryAdbSideload synchronously over D-Bus.
  bool QueryAdbSideloadingStatus();

  const uint16_t listen_port_;
  MessageDispatcher<SubprocessMessage> msg_dispatcher_;
  std::unique_ptr<net_base::Socket> src_;
  std::deque<std::unique_ptr<net_base::SocketForwarder>> fwd_;

  std::optional<uint32_t> arcvm_vsock_cid_;

  const bool dev_mode_enabled_;
  bool adb_sideloading_enabled_ = false;

  base::WeakPtrFactory<AdbProxy> weak_factory_{this};
};

}  // namespace patchpanel

#endif  // PATCHPANEL_ADB_PROXY_H_
